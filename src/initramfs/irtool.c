/*
 * irtool - the small multi-call helper used by the Aalbus initramfs.
 *
 * mksh has no mount, switch_root or modprobe builtins, and pulling in a
 * full userland (or busybox) for a handful of system calls is overkill.
 * This file provides exactly the commands /init needs, plus a cpio
 * writer used on the build host by aalbus-mkinitramfs.
 *
 * Commands (as "irtool CMD ..." or through a symlink named CMD):
 *
 *   mount [-r] [-o opts] [-t type] SRC DIR    mount(2); type probed if omitted,
 *                                             -o loop mounts a file read-only
 *   mount --move SRC DIR                      same as -o move
 *   umount [-l] DIR                           umount2(2), -l = MNT_DETACH
 *   switch_root NEWROOT INIT [ARGS...]        empty the initramfs, chroot, exec
 *   switch_root --check NEWROOT INIT          only check that INIT runs there
 *   modprobe [-q] [-b] [--] NAME|ALIAS...     load modules using modules.dep
 *   losetup FILE                              attach FILE read-only, print /dev/loopN
 *                                             (stays attached; prefer mount -o loop)
 *   blkid DEV...                              print TYPE, LABEL, UUID
 *   findfs LABEL=x | UUID=x | /dev/x          print the matching block device
 *   mkdir [-p] DIR...
 *   sleep SECONDS                             fractions allowed
 *   mkcpio                                    host side: write a newc archive
 *
 * mkcpio reads one entry per line on stdin. A line is either a path
 * relative to the current directory, or a device node written as
 *   nod PATH MODE c|b MAJOR MINOR
 * All entries are owned by 0:0. mtime is $SOURCE_DATE_EPOCH, or 0.
 *
 * Written for musl and Linux. Same licence as the rest of the repository
 * (the Poetic License, see LICENSE).
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <linux/loop.h>

#ifndef MODULE_INIT_COMPRESSED_FILE
#define MODULE_INIT_COMPRESSED_FILE 4
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif

static const char *prog = "irtool";

static void warnx(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void warnx(const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "%s: ", prog);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static int fail(const char *what, const char *arg)
{
	warnx("%s %s: %s", what, arg ? arg : "", strerror(errno));
	return 1;
}

static char *slurp(const char *path, size_t *lenp)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	char *buf = NULL;
	size_t len = 0, cap = 0;

	if (fd < 0)
		return NULL;
	for (;;) {
		ssize_t r;
		if (cap - len < 4096) {
			char *n = realloc(buf, cap ? cap * 2 : 8192);
			if (!n) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = n;
			cap = cap ? cap * 2 : 8192;
		}
		r = read(fd, buf + len, cap - len - 1);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (r == 0)
			break;
		len += (size_t)r;
	}
	close(fd);
	buf[len] = 0;
	if (lenp)
		*lenp = len;
	return buf;
}

/* ------------------------------------------------------------------ */
/* filesystem probing (blkid / findfs / mount without -t)              */
/* ------------------------------------------------------------------ */

struct fsinfo {
	char type[16];
	char label[257];
	char uuid[40];
};

static int readat(int fd, off_t off, void *buf, size_t len)
{
	ssize_t r = pread(fd, buf, len, off);
	return r == (ssize_t)len ? 0 : -1;
}

static uint16_t le16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void fmt_uuid(char *out, const unsigned char *u)
{
	sprintf(out, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
	        "%02x%02x%02x%02x%02x%02x",
	        u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
	        u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

/* copy a fixed-size, NUL- or space-padded label and trim it */
static void copy_label(char *out, const unsigned char *in, size_t n)
{
	size_t i;
	for (i = 0; i < n && in[i]; i++)
		out[i] = (char)in[i];
	out[i] = 0;
	while (i > 0 && out[i - 1] == ' ')
		out[--i] = 0;
}

static int probe_fd(int fd, struct fsinfo *fi)
{
	unsigned char b[1024];

	memset(fi, 0, sizeof *fi);

	/* ext2/3/4: superblock at 1024, magic 0xEF53 at 0x38 */
	if (readat(fd, 1024, b, 256) == 0 && le16(b + 0x38) == 0xEF53) {
		uint32_t compat = le32(b + 0x5c), incompat = le32(b + 0x60);
		if (incompat & ~(uint32_t)0x6) /* anything beyond FILETYPE|RECOVER */
			strcpy(fi->type, "ext4");
		else if (compat & 0x4) /* has_journal */
			strcpy(fi->type, "ext3");
		else
			strcpy(fi->type, "ext2");
		fmt_uuid(fi->uuid, b + 0x68);
		copy_label(fi->label, b + 0x78, 16);
		return 0;
	}
	/* xfs: "XFSB" at 0 */
	if (readat(fd, 0, b, 512) == 0 && memcmp(b, "XFSB", 4) == 0) {
		strcpy(fi->type, "xfs");
		fmt_uuid(fi->uuid, b + 32);
		copy_label(fi->label, b + 108, 12);
		return 0;
	}
	/* squashfs: "hsqs" at 0, no label or uuid */
	if (memcmp(b, "hsqs", 4) == 0) {
		strcpy(fi->type, "squashfs");
		return 0;
	}
	/* vfat: boot sector signature and a FAT type string */
	if (b[510] == 0x55 && b[511] == 0xAA) {
		const unsigned char *ser = NULL, *lab = NULL;
		if (memcmp(b + 0x52, "FAT32   ", 8) == 0) {
			ser = b + 0x43;
			lab = b + 0x47;
		} else if (memcmp(b + 0x36, "FAT1", 4) == 0) {
			ser = b + 0x27;
			lab = b + 0x2b;
		}
		if (ser) {
			uint32_t s = le32(ser);
			strcpy(fi->type, "vfat");
			sprintf(fi->uuid, "%04X-%04X", s >> 16, s & 0xffff);
			copy_label(fi->label, lab, 11);
			if (strcmp(fi->label, "NO NAME") == 0)
				fi->label[0] = 0;
			return 0;
		}
	}
	/* iso9660: primary volume descriptor at 32 KiB */
	if (readat(fd, 0x8000, b, 1024) == 0 && b[0] == 1 &&
	    memcmp(b + 1, "CD001", 5) == 0) {
		const unsigned char *d = b + 0x32d; /* creation date */
		strcpy(fi->type, "iso9660");
		copy_label(fi->label, b + 0x28, 32);
		if (isdigit(d[0]))
			sprintf(fi->uuid, "%.4s-%.2s-%.2s-%.2s-%.2s-%.2s-%.2s",
			        d, d + 4, d + 6, d + 8, d + 10, d + 12, d + 14);
		return 0;
	}
	/* btrfs: superblock at 64 KiB */
	if (readat(fd, 0x10000, b, 1024) == 0 &&
	    memcmp(b + 0x40, "_BHRfS_M", 8) == 0) {
		strcpy(fi->type, "btrfs");
		fmt_uuid(fi->uuid, b + 0x20);
		copy_label(fi->label, b + 0x12b, 256);
		return 0;
	}
	return -1;
}

static int probe_path(const char *path, struct fsinfo *fi)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	int r;
	if (fd < 0)
		return -1;
	r = probe_fd(fd, fi);
	close(fd);
	return r;
}

static int cmd_blkid(int argc, char **argv)
{
	int i, rc = 0;
	for (i = 1; i < argc; i++) {
		struct fsinfo fi;
		if (probe_path(argv[i], &fi) < 0) {
			rc = 2;
			continue;
		}
		printf("%s:", argv[i]);
		if (fi.label[0])
			printf(" LABEL=\"%s\"", fi.label);
		if (fi.uuid[0])
			printf(" UUID=\"%s\"", fi.uuid);
		printf(" TYPE=\"%s\"\n", fi.type);
	}
	return rc;
}

/* Resolve LABEL=, UUID= or a plain path to a device. 0 on success. */
static int findfs(const char *spec, char *out, size_t outlen)
{
	const char *want;
	int bylabel;
	DIR *d;
	struct dirent *de;

	if (strncmp(spec, "LABEL=", 6) == 0) {
		bylabel = 1;
		want = spec + 6;
	} else if (strncmp(spec, "UUID=", 5) == 0) {
		bylabel = 0;
		want = spec + 5;
	} else {
		if (access(spec, F_OK) < 0)
			return -1;
		snprintf(out, outlen, "%s", spec);
		return 0;
	}
	d = opendir("/sys/class/block");
	if (!d)
		return -1;
	while ((de = readdir(d))) {
		char dev[PATH_MAX];
		struct fsinfo fi;
		if (de->d_name[0] == '.')
			continue;
		snprintf(dev, sizeof dev, "/dev/%s", de->d_name);
		if (probe_path(dev, &fi) < 0)
			continue;
		if (bylabel ? strcmp(fi.label, want) == 0
		            : strcasecmp(fi.uuid, want) == 0) {
			snprintf(out, outlen, "%s", dev);
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static int cmd_findfs(int argc, char **argv)
{
	char dev[PATH_MAX];
	if (argc != 2) {
		warnx("usage: findfs LABEL=x|UUID=x|/dev/x");
		return 100;
	}
	if (findfs(argv[1], dev, sizeof dev) < 0)
		return 1;
	puts(dev);
	return 0;
}

/* ------------------------------------------------------------------ */
/* mount / umount / losetup                                            */
/* ------------------------------------------------------------------ */

static const struct {
	const char *name;
	unsigned long set, clear;
} mopts[] = {
	{ "defaults", 0, 0 },
	{ "ro", MS_RDONLY, 0 },
	{ "rw", 0, MS_RDONLY },
	{ "nosuid", MS_NOSUID, 0 },
	{ "suid", 0, MS_NOSUID },
	{ "nodev", MS_NODEV, 0 },
	{ "dev", 0, MS_NODEV },
	{ "noexec", MS_NOEXEC, 0 },
	{ "exec", 0, MS_NOEXEC },
	{ "sync", MS_SYNCHRONOUS, 0 },
	{ "async", 0, MS_SYNCHRONOUS },
	{ "remount", MS_REMOUNT, 0 },
	{ "bind", MS_BIND, 0 },
	{ "rbind", MS_BIND | MS_REC, 0 },
	{ "move", MS_MOVE, 0 },
	{ "noatime", MS_NOATIME, 0 },
	{ "nodiratime", MS_NODIRATIME, 0 },
	{ "relatime", MS_RELATIME, 0 },
	{ "strictatime", MS_STRICTATIME, 0 },
	{ "private", MS_PRIVATE, 0 },
	{ "rprivate", MS_PRIVATE | MS_REC, 0 },
	{ "shared", MS_SHARED, 0 },
	{ "rshared", MS_SHARED | MS_REC, 0 },
	{ "slave", MS_SLAVE, 0 },
	{ "rslave", MS_SLAVE | MS_REC, 0 },
};

/* Split "a,b,c" into flags and a data string of the unknown options. */
static void parse_mopts(char *s, unsigned long *flags, char *data, size_t dlen)
{
	char *tok;
	for (tok = strtok(s, ","); tok; tok = strtok(NULL, ",")) {
		size_t i;
		for (i = 0; i < sizeof mopts / sizeof mopts[0]; i++)
			if (strcmp(tok, mopts[i].name) == 0)
				break;
		if (i < sizeof mopts / sizeof mopts[0]) {
			*flags |= mopts[i].set;
			*flags &= ~mopts[i].clear;
		} else {
			size_t l = strlen(data);
			snprintf(data + l, dlen - l, "%s%s", l ? "," : "", tok);
		}
	}
}

static int loop_attach(const char *file, char *dev, size_t devlen, int autoclear);

static int cmd_mount(int argc, char **argv)
{
	unsigned long flags = 0;
	char data[4096] = "";
	const char *type = NULL;
	struct fsinfo fi;
	char loopdev[32];
	int c, loopfd = -1, rc = 0;

	optind = 1;
	if (argc > 1 && strcmp(argv[1], "--move") == 0) {
		flags |= MS_MOVE;
		argv[1] = argv[0];
		argv++;
		argc--;
	}
	while ((c = getopt(argc, argv, "ro:t:")) != -1) {
		switch (c) {
		case 'r': flags |= MS_RDONLY; break;
		case 'o': parse_mopts(optarg, &flags, data, sizeof data); break;
		case 't': type = optarg; break;
		default:
			warnx("usage: mount [-r] [-o opts] [-t type] SRC DIR");
			return 100;
		}
	}
	if (argc - optind != 2) {
		warnx("usage: mount [-r] [-o opts] [-t type] SRC DIR");
		return 100;
	}
	if (strstr(data, "loop")) {
		/* -o loop: drop it from the data string, attach SRC to a loop
		 * device that is detached again once it is unmounted */
		char *tok, *save;
		char rest[sizeof data] = "";
		for (tok = strtok_r(data, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
			if (strcmp(tok, "loop") == 0) {
				loopfd = loop_attach(argv[optind], loopdev, sizeof loopdev, 1);
				if (loopfd < 0)
					return 1;
				argv[optind] = loopdev;
				flags |= MS_RDONLY; /* loop_attach makes it read-only */
			} else {
				size_t l = strlen(rest);
				snprintf(rest + l, sizeof rest - l, "%s%s", l ? "," : "", tok);
			}
		}
		strcpy(data, rest);
	}
	if (!(flags & (MS_BIND | MS_MOVE | MS_REMOUNT)) &&
	    (!type || strcmp(type, "auto") == 0)) {
		if (probe_path(argv[optind], &fi) < 0) {
			warnx("%s: unknown filesystem type", argv[optind]);
			return 1;
		}
		type = fi.type;
	}
	if (mount(argv[optind], argv[optind + 1], type, flags,
	          data[0] ? data : NULL) < 0)
		rc = fail("mount", argv[optind + 1]);
	if (loopfd >= 0)
		close(loopfd); /* the mount holds the device now, or it is freed */
	return rc;
}

static int cmd_umount(int argc, char **argv)
{
	int flags = 0, i = 1, rc = 0;
	if (argc > 1 && strcmp(argv[1], "-l") == 0) {
		flags = MNT_DETACH;
		i++;
	}
	for (; i < argc; i++)
		if (umount2(argv[i], flags) < 0)
			rc = fail("umount", argv[i]);
	return rc;
}

/*
 * Attach FILE read-only to a free loop device. Returns an open fd on the
 * device and writes its path to dev. With autoclear the kernel detaches
 * the device when its last user goes away, so the caller must keep the fd
 * open until something else (a mount) holds the device.
 */
static int loop_attach(const char *file, char *dev, size_t devlen, int autoclear)
{
	int ctl, ffd, lfd = -1, n, e;

	ffd = open(file, O_RDONLY | O_CLOEXEC);
	if (ffd < 0) {
		fail("open", file);
		return -1;
	}
	ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) {
		fail("open", "/dev/loop-control");
		close(ffd);
		return -1;
	}
	for (;;) {
		struct loop_config lc;
		struct loop_info64 li;
		n = ioctl(ctl, LOOP_CTL_GET_FREE);
		if (n < 0) {
			fail("LOOP_CTL_GET_FREE", NULL);
			break;
		}
		snprintf(dev, devlen, "/dev/loop%d", n);
		lfd = open(dev, O_RDONLY | O_CLOEXEC);
		if (lfd < 0) {
			fail("open", dev);
			break;
		}
		/* LOOP_CONFIGURE (Linux 5.8+) sets the file and flags in one go */
		memset(&lc, 0, sizeof lc);
		lc.fd = (unsigned)ffd;
		lc.info.lo_flags = LO_FLAGS_READ_ONLY | (autoclear ? LO_FLAGS_AUTOCLEAR : 0);
		snprintf((char *)lc.info.lo_file_name, sizeof lc.info.lo_file_name, "%s", file);
		if (ioctl(lfd, LOOP_CONFIGURE, &lc) == 0)
			break;
		if ((errno == EINVAL || errno == ENOTTY) && ioctl(lfd, LOOP_SET_FD, ffd) == 0) {
			/* older kernel: attach first, then set the flags */
			memset(&li, 0, sizeof li);
			li.lo_flags = autoclear ? LO_FLAGS_AUTOCLEAR : 0;
			snprintf((char *)li.lo_file_name, sizeof li.lo_file_name, "%s", file);
			if (ioctl(lfd, LOOP_SET_STATUS64, &li) < 0)
				warnx("LOOP_SET_STATUS64 %s: %s", dev, strerror(errno));
			break;
		}
		e = errno;
		close(lfd);
		lfd = -1;
		if (e != EBUSY) { /* EBUSY: lost a race, try the next free one */
			errno = e;
			fail("attach loop", dev);
			break;
		}
	}
	close(ffd);
	close(ctl);
	return lfd;
}

static int cmd_losetup(int argc, char **argv)
{
	char dev[32];
	int fd;

	if (argc != 2) {
		warnx("usage: losetup FILE");
		return 100;
	}
	fd = loop_attach(argv[1], dev, sizeof dev, 0);
	if (fd < 0)
		return 1;
	close(fd);
	puts(dev);
	return 0;
}

/* ------------------------------------------------------------------ */
/* switch_root                                                         */
/* ------------------------------------------------------------------ */

/* Delete everything below dirfd that lives on device rootdev. */
static void rm_tree(int dirfd, dev_t rootdev)
{
	DIR *d = fdopendir(dirfd);
	struct dirent *de;

	if (!d) {
		close(dirfd);
		return;
	}
	while ((de = readdir(d))) {
		struct stat st;
		int isdir;
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0)
			continue;
		if (st.st_dev != rootdev) /* a mount point: leave it alone */
			continue;
		isdir = S_ISDIR(st.st_mode);
		if (isdir) {
			int fd = openat(dirfd, de->d_name,
			                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (fd >= 0)
				rm_tree(fd, rootdev);
		}
		unlinkat(dirfd, de->d_name, isdir ? AT_REMOVEDIR : 0);
	}
	closedir(d);
}

/* Is INIT executable when seen from inside NEWROOT (cwd)? Absolute
 * symlinks such as /sbin/init -> /etc/s6-linux-init/current/bin/init
 * only resolve correctly after a chroot, so check in a child. */
static int init_ok(const char *init)
{
	int status;
	pid_t pid = fork();
	if (pid < 0)
		return 0;
	if (pid == 0)
		_exit(chroot(".") == 0 && chdir("/") == 0 && access(init, X_OK) == 0 ? 0 : 1);
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* PID 1 must never exit: if switching fails, fall back to a shell. */
static int switch_failed(void)
{
	if (getpid() == 1) {
		warnx("switch_root failed, starting a rescue shell");
		for (;;) {
			pid_t pid = fork();
			if (pid == 0) {
				execl("/bin/mksh", "mksh", "-i", (char *)NULL);
				_exit(127);
			}
			if (pid > 0)
				while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
					;
			sleep(1);
		}
	}
	return 1;
}

static int cmd_switch_root(int argc, char **argv)
{
	struct stat rst, nst;
	struct statfs sfs;
	int fd, check = 0;

	if (argc > 1 && strcmp(argv[1], "--check") == 0) {
		check = 1;
		argv[1] = argv[0];
		argv++;
		argc--;
	}
	if (argc < 3) {
		warnx("usage: switch_root [--check] NEWROOT INIT [ARGS...]");
		return 100;
	}
	if (chdir(argv[1]) < 0) {
		fail("chdir", argv[1]);
		return check ? 1 : switch_failed();
	}
	if (!init_ok(argv[2])) {
		warnx("%s: not executable inside %s", argv[2], argv[1]);
		return check ? 1 : switch_failed();
	}
	if (check)
		return 0;
	if (getpid() != 1) {
		warnx("must be run as PID 1");
		return 1;
	}
	if (stat("/", &rst) < 0 || stat(".", &nst) < 0) {
		fail("stat", argv[1]);
		return switch_failed();
	}
	if (rst.st_dev == nst.st_dev) {
		warnx("%s is not a mount point", argv[1]);
		return switch_failed();
	}
	if (statfs("/", &sfs) < 0 ||
	    (sfs.f_type != (typeof(sfs.f_type))RAMFS_MAGIC &&
	     sfs.f_type != (typeof(sfs.f_type))TMPFS_MAGIC)) {
		warnx("/ is not an initramfs, refusing to empty it");
		return switch_failed();
	}
	fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0)
		rm_tree(fd, rst.st_dev);
	/* From here on the initramfs is gone; there is nothing to fall back to. */
	if (mount(".", "/", NULL, MS_MOVE, NULL) < 0)
		return fail("mount --move", argv[1]);
	if (chroot(".") < 0)
		return fail("chroot", argv[1]);
	if (chdir("/") < 0)
		return fail("chdir", "/");
	execv(argv[2], argv + 2);
	return fail("exec", argv[2]);
}

/* ------------------------------------------------------------------ */
/* modprobe                                                            */
/* ------------------------------------------------------------------ */

struct mod {
	char *name;  /* normalised: '-' -> '_' */
	char *path;  /* relative to the modules directory */
	char *deps;  /* space-separated paths, as in modules.dep */
	int state;   /* 0 = not tried, 1 = loading/loaded, -1 = failed */
};

static struct mod *mods;
static size_t nmods;
static char moddir[512];
static char *builtin, *aliases, *cmdline;
static int quiet;

static void normalise(char *s)
{
	for (; *s; s++)
		if (*s == '-')
			*s = '_';
}

/* "kernel/fs/overlayfs/overlay.ko.zst" -> "overlay" */
static char *modname_of(const char *path)
{
	const char *b = strrchr(path, '/');
	char *n, *dot;
	n = strdup(b ? b + 1 : path);
	if (!n)
		return NULL;
	dot = strstr(n, ".ko");
	if (dot)
		*dot = 0;
	normalise(n);
	return n;
}

static int load_index(void)
{
	struct utsname u;
	char path[PATH_MAX], *dep, *line, *save;

	if (mods)
		return 0;
	if (uname(&u) < 0)
		return -1;
	snprintf(moddir, sizeof moddir, "/lib/modules/%s", u.release);
	snprintf(path, sizeof path, "%s/modules.dep", moddir);
	dep = slurp(path, NULL);
	if (!dep) {
		if (!quiet)
			warnx("modprobe: cannot read %s: %s", path, strerror(errno));
		return -1;
	}
	for (line = strtok_r(dep, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *colon = strchr(line, ':');
		struct mod *m;
		if (!colon)
			continue;
		*colon = 0;
		m = realloc(mods, (nmods + 1) * sizeof *mods);
		if (!m)
			return -1;
		mods = m;
		m = &mods[nmods++];
		m->path = line;
		m->deps = colon + 1;
		m->name = modname_of(line);
		m->state = 0;
	}
	snprintf(path, sizeof path, "%s/modules.builtin", moddir);
	builtin = slurp(path, NULL);
	snprintf(path, sizeof path, "%s/modules.alias", moddir);
	aliases = slurp(path, NULL);
	cmdline = slurp("/proc/cmdline", NULL);
	return 0;
}

static struct mod *find_mod(const char *name)
{
	size_t i;
	for (i = 0; i < nmods; i++)
		if (strcmp(mods[i].name, name) == 0)
			return &mods[i];
	return NULL;
}

static int is_builtin(const char *name)
{
	const char *p = builtin;
	while (p && *p) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		char line[PATH_MAX], *n;
		int hit;
		if (len < sizeof line) {
			memcpy(line, p, len);
			line[len] = 0;
			n = modname_of(line);
			hit = n && strcmp(n, name) == 0;
			free(n);
			if (hit)
				return 1;
		}
		p = e ? e + 1 : NULL;
	}
	return 0;
}

/* Is NAME in a comma list given as KEY=a,b,c on the kernel command line? */
static int cmdline_list_has(const char *key, const char *name)
{
	char *copy, *tok, *save;
	size_t kl = strlen(key);
	int hit = 0;

	if (!cmdline || !(copy = strdup(cmdline)))
		return 0;
	for (tok = strtok_r(copy, " \t\n", &save); tok && !hit;
	     tok = strtok_r(NULL, " \t\n", &save)) {
		char *item, *s2;
		if (strncmp(tok, key, kl) != 0 || tok[kl] != '=')
			continue;
		for (item = strtok_r(tok + kl + 1, ",", &s2); item;
		     item = strtok_r(NULL, ",", &s2)) {
			normalise(item);
			if (strcmp(item, name) == 0)
				hit = 1;
		}
	}
	free(copy);
	return hit;
}

/* Collect "NAME.param=value" from the kernel command line. */
static void cmdline_params(const char *name, char *out, size_t outlen)
{
	char *copy, *tok, *save;
	size_t nl = strlen(name);

	out[0] = 0;
	if (!cmdline || !(copy = strdup(cmdline)))
		return;
	for (tok = strtok_r(copy, " \t\n", &save); tok;
	     tok = strtok_r(NULL, " \t\n", &save)) {
		char *dot = strchr(tok, '.'), *eq = strchr(tok, '=');
		if (!dot || (eq && eq < dot) || (size_t)(dot - tok) != nl)
			continue;
		*dot = 0;
		normalise(tok);
		if (strcmp(tok, name) == 0) {
			size_t l = strlen(out);
			snprintf(out + l, outlen - l, "%s%s", l ? " " : "", dot + 1);
		}
	}
	free(copy);
}

static int insmod(struct mod *m)
{
	char path[PATH_MAX], params[1024];
	int fd, flags = 0;
	const char *ext = strstr(m->path, ".ko");

	snprintf(path, sizeof path, "%s/%s", moddir, m->path);
	if (ext && ext[3] == '.')
		flags = MODULE_INIT_COMPRESSED_FILE; /* kernel decompresses */
	cmdline_params(m->name, params, sizeof params);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (!quiet)
			warnx("modprobe: %s: %s", path, strerror(errno));
		return -1;
	}
	if (syscall(SYS_finit_module, fd, params, flags) < 0 && errno != EEXIST) {
		if (!quiet)
			warnx("modprobe: %s: %s", m->name, strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int load_mod(struct mod *m, int blacklist, int depth)
{
	char *deps, *tok, *save, *list[64];
	int n = 0, i;
	char sys[PATH_MAX];

	if (m->state)
		return m->state > 0 ? 0 : -1;
	if (depth > 32)
		return -1;
	if (blacklist && cmdline_list_has("modprobe.blacklist", m->name))
		return -1;
	m->state = 1;
	snprintf(sys, sizeof sys, "/sys/module/%s/initstate", m->name);
	if (access(sys, F_OK) == 0)
		return 0;
	/* modules.dep lists dependencies so that the last one goes first */
	deps = strdup(m->deps);
	for (tok = deps ? strtok_r(deps, " \t", &save) : NULL; tok && n < 64;
	     tok = strtok_r(NULL, " \t", &save))
		list[n++] = tok;
	for (i = n - 1; i >= 0; i--) {
		char *dn = modname_of(list[i]);
		struct mod *d = dn ? find_mod(dn) : NULL;
		free(dn);
		if (d)
			load_mod(d, 0, depth + 1);
	}
	free(deps);
	if (insmod(m) < 0) {
		m->state = -1;
		return -1;
	}
	return 0;
}

static int modprobe_one(const char *arg, int blacklist)
{
	char name[256];
	struct mod *m;
	const char *p;
	int found = 0;

	snprintf(name, sizeof name, "%s", arg);
	normalise(name);
	if ((m = find_mod(name)))
		return load_mod(m, blacklist, 0);
	if (is_builtin(name))
		return 0;
	/* not a module name: try it as an alias ("alias PATTERN MODULE") */
	for (p = aliases; p && *p;) {
		const char *e = strchr(p, '\n');
		size_t len = e ? (size_t)(e - p) : strlen(p);
		char line[1024], pat[1024], mn[256];
		if (len < sizeof line) {
			memcpy(line, p, len);
			line[len] = 0;
			if (sscanf(line, "alias %1023s %255s", pat, mn) == 2 &&
			    fnmatch(pat, arg, 0) == 0) {
				normalise(mn);
				found = 1;
				if ((m = find_mod(mn)))
					load_mod(m, 1, 0); /* aliases always honour the blacklist */
			}
		}
		p = e ? e + 1 : NULL;
	}
	if (!found && !quiet)
		warnx("modprobe: module %s not found", arg);
	return found ? 0 : -1;
}

static int cmd_modprobe(int argc, char **argv)
{
	int i, rc = 0, blacklist = 0, opts = 1;

	for (i = 1; i < argc && opts && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "--") == 0)
			opts = 0;
		else if (strcmp(argv[i], "-q") == 0)
			quiet = 1;
		else if (strcmp(argv[i], "-b") == 0)
			blacklist = 1;
		else if (strcmp(argv[i], "-qb") == 0 || strcmp(argv[i], "-bq") == 0)
			quiet = blacklist = 1;
		/* other options (-a, -s, ...) are accepted and ignored */
	}
	if (load_index() < 0)
		return 1;
	for (; i < argc; i++)
		if (modprobe_one(argv[i], blacklist) < 0)
			rc = 1;
	return rc;
}

/* ------------------------------------------------------------------ */
/* mkdir, sleep                                                        */
/* ------------------------------------------------------------------ */

static int mkdir_p(char *path)
{
	char *p;
	for (p = path + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = 0;
		if (mkdir(path, 0755) < 0 && errno != EEXIST) {
			*p = '/';
			return -1;
		}
		*p = '/';
	}
	if (mkdir(path, 0755) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

static int cmd_mkdir(int argc, char **argv)
{
	int i = 1, parents = 0, rc = 0;
	if (argc > 1 && strcmp(argv[1], "-p") == 0) {
		parents = 1;
		i++;
	}
	for (; i < argc; i++)
		if ((parents ? mkdir_p(argv[i]) : mkdir(argv[i], 0755)) < 0)
			rc = fail("mkdir", argv[i]);
	return rc;
}

static int cmd_sleep(int argc, char **argv)
{
	double s;
	struct timespec ts;
	if (argc != 2) {
		warnx("usage: sleep SECONDS");
		return 100;
	}
	s = strtod(argv[1], NULL);
	if (s < 0)
		s = 0;
	ts.tv_sec = (time_t)s;
	ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
	return 0;
}

/* ------------------------------------------------------------------ */
/* mkcpio (newc format, as the kernel's initramfs unpacker expects)    */
/* ------------------------------------------------------------------ */

static unsigned long cpio_ino = 1;
static unsigned long cpio_mtime;
static unsigned long long cpio_off;

static void cpio_write(const void *p, size_t n)
{
	if (fwrite(p, 1, n, stdout) != n) {
		warnx("mkcpio: write error");
		exit(1);
	}
	cpio_off += n;
}

static void cpio_pad(void)
{
	static const char z[4];
	if (cpio_off & 3)
		cpio_write(z, 4 - (cpio_off & 3));
}

static void cpio_header(const char *name, unsigned mode, unsigned long size,
                        unsigned rmaj, unsigned rmin)
{
	char h[160];
	size_t nl = strlen(name) + 1;
	snprintf(h, sizeof h,
	         "070701%08lX%08X%08X%08X%08X%08lX%08lX%08X%08X%08X%08X%08lX%08X",
	         cpio_ino++, mode, 0, 0, S_ISDIR(mode) ? 2 : 1, cpio_mtime, size,
	         0, 0, rmaj, rmin, (unsigned long)nl, 0);
	cpio_write(h, 110);
	cpio_write(name, nl);
	cpio_pad();
}

static int cpio_add(const char *path)
{
	struct stat st;
	const char *name = path;

	while (name[0] == '.' && name[1] == '/')
		name += 2;
	while (name[0] == '/')
		name++;
	if (!*name || strcmp(name, ".") == 0)
		return 0;
	if (lstat(path, &st) < 0)
		return fail("mkcpio: lstat", path);
	if (S_ISREG(st.st_mode)) {
		char buf[65536];
		size_t r, left = (size_t)st.st_size;
		FILE *f = fopen(path, "rb");
		if (!f)
			return fail("mkcpio: open", path);
		cpio_header(name, st.st_mode, (unsigned long)st.st_size, 0, 0);
		while (left && (r = fread(buf, 1, left < sizeof buf ? left : sizeof buf, f)) > 0) {
			cpio_write(buf, r);
			left -= r;
		}
		fclose(f);
		if (left) {
			warnx("mkcpio: %s changed size while reading", path);
			return 1;
		}
		cpio_pad();
	} else if (S_ISLNK(st.st_mode)) {
		char target[PATH_MAX];
		ssize_t n = readlink(path, target, sizeof target - 1);
		if (n < 0)
			return fail("mkcpio: readlink", path);
		cpio_header(name, st.st_mode, (unsigned long)n, 0, 0);
		cpio_write(target, (size_t)n);
		cpio_pad();
	} else if (S_ISDIR(st.st_mode)) {
		cpio_header(name, st.st_mode, 0, 0, 0);
	} else if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
		cpio_header(name, st.st_mode, 0, major(st.st_rdev), minor(st.st_rdev));
	} else {
		warnx("mkcpio: %s: unsupported file type, skipped", path);
	}
	return 0;
}

static int cmd_mkcpio(int argc, char **argv)
{
	char line[PATH_MAX + 64];
	const char *sde = getenv("SOURCE_DATE_EPOCH");
	int rc = 0;

	(void)argc;
	(void)argv;
	cpio_mtime = sde ? strtoul(sde, NULL, 10) : 0;
	while (fgets(line, sizeof line, stdin)) {
		char path[PATH_MAX], t;
		unsigned mode, maj, min;
		line[strcspn(line, "\n")] = 0;
		if (!line[0])
			continue;
		if (sscanf(line, "nod %4095s %o %c %u %u", path, &mode, &t, &maj, &min) == 5) {
			char *n = path;
			while (*n == '/')
				n++;
			cpio_header(n, (mode & 07777) | (t == 'b' ? S_IFBLK : S_IFCHR), 0, maj, min);
			continue;
		}
		rc |= cpio_add(line);
	}
	cpio_header("TRAILER!!!", 0, 0, 0, 0);
	/* pad the archive to a 512-byte boundary, like other cpio writers */
	while (cpio_off & 511)
		cpio_write("", 1);
	if (fflush(stdout) != 0) {
		warnx("mkcpio: write error");
		return 1;
	}
	return rc;
}

/* ------------------------------------------------------------------ */

static const struct {
	const char *name;
	int (*fn)(int, char **);
} cmds[] = {
	{ "blkid", cmd_blkid },
	{ "findfs", cmd_findfs },
	{ "losetup", cmd_losetup },
	{ "mkcpio", cmd_mkcpio },
	{ "mkdir", cmd_mkdir },
	{ "modprobe", cmd_modprobe },
	{ "mount", cmd_mount },
	{ "sleep", cmd_sleep },
	{ "switch_root", cmd_switch_root },
	{ "umount", cmd_umount },
};

int main(int argc, char **argv)
{
	const char *base = strrchr(argv[0], '/');
	size_t i;

	base = base ? base + 1 : argv[0];
	if (strcmp(base, "irtool") == 0) {
		if (argc < 2) {
			fputs("usage: irtool COMMAND [ARGS...]\ncommands:", stderr);
			for (i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
				fprintf(stderr, " %s", cmds[i].name);
			fputc('\n', stderr);
			return 100;
		}
		argv++;
		argc--;
		base = argv[0];
	}
	for (i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
		if (strcmp(base, cmds[i].name) == 0) {
			prog = cmds[i].name;
			return cmds[i].fn(argc, argv);
		}
	fprintf(stderr, "irtool: unknown command %s\n", base);
	return 100;
}
