// SPDX-License-Identifier: GPL-2.0
/*
 * Tests for the recursive_rm() system call.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest_harness.h"

#ifndef __NR_recursive_rm
#define __NR_recursive_rm 473
#endif
#ifndef RECURSIVE_RM_FOLLOW_MOUNTS
#define RECURSIVE_RM_FOLLOW_MOUNTS	0x0001
#endif
#ifndef RECURSIVE_RM_CONTINUE
#define RECURSIVE_RM_CONTINUE		0x0002
#endif

#define NOBODY 65534

static int sys_recursive_rm(int dfd, const char *path, unsigned int flags)
{
	return syscall(__NR_recursive_rm, dfd, path, flags);
}

/* returns -errno, 0 on success */
static int rrm(int dfd, const char *path, unsigned int flags)
{
	return sys_recursive_rm(dfd, path, flags) ? -errno : 0;
}

static bool exists(int dfd, const char *path)
{
	return !faccessat(dfd, path, F_OK, AT_SYMLINK_NOFOLLOW);
}

static int touch(int dfd, const char *path)
{
	int fd = openat(dfd, path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

	if (fd < 0)
		return -1;
	if (write(fd, "x", 1) != 1) {
		close(fd);
		return -1;
	}
	return close(fd);
}

/* Create @nfiles files and @ndirs directories in @dfd/@dir, @depth levels deep. */
static int make_tree(int dfd, const char *dir, int depth, int ndirs, int nfiles)
{
	char name[32];
	int fd, i;

	if (mkdirat(dfd, dir, 0755) && errno != EEXIST)
		return -1;
	fd = openat(dfd, dir, O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	for (i = 0; i < nfiles; i++) {
		snprintf(name, sizeof(name), "f%d", i);
		if (touch(fd, name))
			goto err;
	}
	if (symlinkat("f0", fd, "link") && errno != EEXIST)
		goto err;
	if (depth > 0) {
		for (i = 0; i < ndirs; i++) {
			snprintf(name, sizeof(name), "d%d", i);
			if (make_tree(fd, name, depth - 1, ndirs, nfiles))
				goto err;
		}
	}
	return close(fd);
err:
	close(fd);
	return -1;
}

static int run_as_nobody(int dfd, const char *path, unsigned int flags)
{
	int status;
	pid_t pid;

	pid = fork();
	if (pid < 0)
		return -EIO;
	if (!pid) {
		if (setresgid(NOBODY, NOBODY, NOBODY) ||
		    setresuid(NOBODY, NOBODY, NOBODY))
			_exit(255);
		_exit(-rrm(dfd, path, flags));
	}
	if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
		return -EIO;
	return -WEXITSTATUS(status);
}

FIXTURE(rrm) {
	char base[64];
	char img[64];
	int dfd;
};

FIXTURE_VARIANT(rrm) {
	const char *fstype;
};

FIXTURE_VARIANT_ADD(rrm, tmpfs) { .fstype = "tmpfs" };
FIXTURE_VARIANT_ADD(rrm, ramfs) { .fstype = "ramfs" };
FIXTURE_VARIANT_ADD(rrm, ext4) { .fstype = "ext4" };

FIXTURE_SETUP(rrm)
{
	char cmd[256];

	self->dfd = -1;
	self->img[0] = '\0';
	if (getuid())
		SKIP(return, "needs root");
	ASSERT_EQ(unshare(CLONE_NEWNS), 0);
	ASSERT_EQ(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), 0);

	strcpy(self->base, "/tmp/rrm_test.XXXXXX");
	ASSERT_NE(mkdtemp(self->base), NULL);

	if (!strcmp(variant->fstype, "ext4")) {
		/* back the image with tmpfs so that it stays in memory */
		strcpy(self->img, "/tmp/rrm_img.XXXXXX");
		ASSERT_NE(mkdtemp(self->img), NULL);
		ASSERT_EQ(mount("tmpfs", self->img, "tmpfs", 0, "size=1G"), 0);
		snprintf(cmd, sizeof(cmd),
			 "truncate -s 900M %1$s/img && mkfs.ext4 -q -N 300000 %1$s/img && mount -o loop %1$s/img %2$s",
			 self->img, self->base);
		if (system(cmd))
			SKIP(return, "cannot set up ext4 on loop");
	} else {
		ASSERT_EQ(mount(variant->fstype, self->base, variant->fstype,
				0, NULL), 0);
	}
	ASSERT_EQ(chmod(self->base, 0777), 0);
	self->dfd = open(self->base, O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(self->dfd, 0);
}

FIXTURE_TEARDOWN(rrm)
{
	if (self->dfd >= 0)
		close(self->dfd);
	umount2(self->base, MNT_DETACH);
	rmdir(self->base);
	if (self->img[0]) {
		umount2(self->img, MNT_DETACH);
		rmdir(self->img);
	}
}

TEST_F(rrm, empty_dir)
{
	ASSERT_EQ(mkdirat(self->dfd, "t", 0755), 0);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
}

TEST_F(rrm, tree)
{
	/* 1 + 6 + 36 + 216 dirs, 20 files and a symlink each */
	ASSERT_EQ(make_tree(self->dfd, "t", 3, 6, 20), 0);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
}

TEST_F(rrm, wide)
{
	/* many batches in one directory, interleaving files and dirs */
	char name[32];
	int fd, i;

	ASSERT_EQ(mkdirat(self->dfd, "t", 0755), 0);
	fd = openat(self->dfd, "t", O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	for (i = 0; i < 30000; i++) {
		snprintf(name, sizeof(name), "a_rather_long_file_name_%d", i);
		ASSERT_EQ(touch(fd, name), 0);
		if (i % 100 == 0) {
			snprintf(name, sizeof(name), "dir%d", i);
			ASSERT_EQ(make_tree(fd, name, 1, 2, 3), 0);
		}
	}
	close(fd);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
}

TEST_F(rrm, deep)
{
	/* deeper than PATH_MAX allows to name */
	int fd, next, i;

	ASSERT_EQ(mkdirat(self->dfd, "t", 0755), 0);
	fd = openat(self->dfd, "t", O_DIRECTORY | O_CLOEXEC);
	ASSERT_GE(fd, 0);
	for (i = 0; i < 5000; i++) {
		ASSERT_EQ(touch(fd, "file"), 0);
		ASSERT_EQ(mkdirat(fd, "d", 0755), 0);
		next = openat(fd, "d", O_DIRECTORY | O_CLOEXEC);
		ASSERT_GE(next, 0);
		close(fd);
		fd = next;
	}
	close(fd);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
}

TEST_F(rrm, symlinks_not_followed)
{
	ASSERT_EQ(make_tree(self->dfd, "outside", 1, 2, 2), 0);
	ASSERT_EQ(make_tree(self->dfd, "t", 1, 2, 2), 0);
	ASSERT_EQ(symlinkat("../outside", self->dfd, "t/to_outside"), 0);
	ASSERT_EQ(symlinkat("../../outside/f0", self->dfd, "t/d0/to_file"), 0);
	ASSERT_EQ(symlinkat("outside", self->dfd, "link_to_dir"), 0);

	/* a symlink as the target is not a directory */
	ASSERT_EQ(rrm(self->dfd, "link_to_dir", 0), -ENOTDIR);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
	ASSERT_TRUE(exists(self->dfd, "outside/f0"));
	ASSERT_TRUE(exists(self->dfd, "outside/d1/f1"));
}

TEST_F(rrm, bad_args)
{
	ASSERT_EQ(touch(self->dfd, "file"), 0);
	ASSERT_EQ(mkdirat(self->dfd, "t", 0755), 0);
	ASSERT_EQ(rrm(self->dfd, "file", 0), -ENOTDIR);
	ASSERT_EQ(rrm(self->dfd, "nonexistent", 0), -ENOENT);
	ASSERT_EQ(rrm(self->dfd, "t", 0x4), -EINVAL);
	ASSERT_EQ(rrm(self->dfd, "t", ~0U), -EINVAL);
	ASSERT_EQ(rrm(self->dfd, "t/.", 0), -EINVAL);
	ASSERT_EQ(rrm(self->dfd, "t/..", 0), -ENOTEMPTY);
	ASSERT_EQ(rrm(AT_FDCWD, "/", 0), -EBUSY);
	ASSERT_TRUE(exists(self->dfd, "t"));
	ASSERT_TRUE(exists(self->dfd, "file"));

	/* absolute path, ignoring dfd */
	char path[128];

	snprintf(path, sizeof(path), "%s/t", self->base);
	ASSERT_EQ(rrm(-1, path, 0), 0);
	ASSERT_FALSE(exists(self->dfd, "t"));
}

/* t/mnt has hidden files under a tmpfs mounted on it */
static void setup_mount(struct __test_metadata *_metadata, int dfd,
			const char *base)
{
	char path[128];

	ASSERT_EQ(make_tree(dfd, "t", 1, 3, 3), 0);
	ASSERT_EQ(make_tree(dfd, "t/mnt", 1, 2, 2), 0);
	ASSERT_EQ(touch(dfd, "t/mnt/hidden"), 0);
	snprintf(path, sizeof(path), "%s/t/mnt", base);
	ASSERT_EQ(mount("tmpfs", path, "tmpfs", 0, NULL), 0);
	ASSERT_EQ(make_tree(dfd, "t/mnt", 1, 2, 2), 0);
	ASSERT_EQ(touch(dfd, "t/mnt/on_top"), 0);
	ASSERT_FALSE(exists(dfd, "t/mnt/hidden"));
}

TEST_F(rrm, mount_no_follow)
{
	char path[128];

	setup_mount(_metadata, self->dfd, self->base);
	ASSERT_EQ(rrm(self->dfd, "t", RECURSIVE_RM_CONTINUE), -EBUSY);

	/* the mounted fs is untouched, everything else is gone */
	ASSERT_TRUE(exists(self->dfd, "t/mnt/on_top"));
	ASSERT_TRUE(exists(self->dfd, "t/mnt/d1/f1"));
	ASSERT_FALSE(exists(self->dfd, "t/f0"));
	ASSERT_FALSE(exists(self->dfd, "t/d0"));

	/* the files under the mount were removed */
	snprintf(path, sizeof(path), "%s/t/mnt", self->base);
	ASSERT_EQ(umount(path), 0);
	ASSERT_TRUE(exists(self->dfd, "t/mnt"));
	ASSERT_FALSE(exists(self->dfd, "t/mnt/hidden"));
	ASSERT_FALSE(exists(self->dfd, "t/mnt/d0"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_F(rrm, mount_follow)
{
	char path[128];

	setup_mount(_metadata, self->dfd, self->base);
	ASSERT_EQ(rrm(self->dfd, "t", RECURSIVE_RM_FOLLOW_MOUNTS |
					RECURSIVE_RM_CONTINUE), -EBUSY);

	/* the mounted fs was emptied, the mountpoint stays */
	ASSERT_TRUE(exists(self->dfd, "t/mnt"));
	ASSERT_FALSE(exists(self->dfd, "t/mnt/on_top"));
	ASSERT_FALSE(exists(self->dfd, "t/mnt/d0"));
	ASSERT_FALSE(exists(self->dfd, "t/f0"));

	/* the files under the mount were not touched */
	snprintf(path, sizeof(path), "%s/t/mnt", self->base);
	ASSERT_EQ(umount(path), 0);
	ASSERT_TRUE(exists(self->dfd, "t/mnt/hidden"));
	ASSERT_TRUE(exists(self->dfd, "t/mnt/d1/f1"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_F(rrm, mount_fail_fast)
{
	char path[128];

	setup_mount(_metadata, self->dfd, self->base);
	ASSERT_EQ(rrm(self->dfd, "t", 0), -EBUSY);
	ASSERT_TRUE(exists(self->dfd, "t/mnt/on_top"));
	snprintf(path, sizeof(path), "%s/t/mnt", self->base);
	ASSERT_EQ(umount(path), 0);
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_F(rrm, mount_target)
{
	char path[128];

	ASSERT_EQ(make_tree(self->dfd, "t", 1, 2, 2), 0);
	snprintf(path, sizeof(path), "%s/t", self->base);
	ASSERT_EQ(mount("tmpfs", path, "tmpfs", 0, NULL), 0);
	ASSERT_EQ(make_tree(self->dfd, "t", 2, 2, 2), 0);

	/* the walk starts on the mounted fs, the mountpoint stays */
	ASSERT_EQ(rrm(self->dfd, "t", 0), -EBUSY);
	ASSERT_TRUE(exists(self->dfd, "t"));
	ASSERT_FALSE(exists(self->dfd, "t/f0"));
	ASSERT_FALSE(exists(self->dfd, "t/d0"));

	ASSERT_EQ(umount(path), 0);
	ASSERT_TRUE(exists(self->dfd, "t/f0"));
	ASSERT_TRUE(exists(self->dfd, "t/d1/f1"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

/* t is owned by nobody, but t/d1/ro is not removable by nobody */
static void setup_perm(struct __test_metadata *_metadata, int dfd,
		       const char *base)
{
	char cmd[256];

	ASSERT_EQ(make_tree(dfd, "t", 2, 3, 10), 0);
	ASSERT_EQ(make_tree(dfd, "t/d1/ro", 1, 2, 2), 0);
	snprintf(cmd, sizeof(cmd), "chown -R %d:%d %s/t", NOBODY, NOBODY, base);
	ASSERT_EQ(system(cmd), 0);
	ASSERT_EQ(fchownat(dfd, "t/d1/ro", 0, 0, 0), 0);
	ASSERT_EQ(fchmodat(dfd, "t/d1/ro", 0555, 0), 0);
}

TEST_F(rrm, perm_fail_fast)
{
	setup_perm(_metadata, self->dfd, self->base);
	ASSERT_EQ(run_as_nobody(self->dfd, "t", 0), -EACCES);
	ASSERT_TRUE(exists(self->dfd, "t/d1/ro/f0"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_F(rrm, perm_continue)
{
	setup_perm(_metadata, self->dfd, self->base);
	ASSERT_EQ(run_as_nobody(self->dfd, "t", RECURSIVE_RM_CONTINUE), -EACCES);

	/* only the unremovable entries and their ancestors are left */
	ASSERT_TRUE(exists(self->dfd, "t/d1/ro/f0"));
	ASSERT_TRUE(exists(self->dfd, "t/d1/ro/d1"));
	/* ro/d1 is still owned by nobody, so it was emptied */
	ASSERT_FALSE(exists(self->dfd, "t/d1/ro/d1/f1"));
	ASSERT_FALSE(exists(self->dfd, "t/f0"));
	ASSERT_FALSE(exists(self->dfd, "t/link"));
	ASSERT_FALSE(exists(self->dfd, "t/d0"));
	ASSERT_FALSE(exists(self->dfd, "t/d2"));
	ASSERT_FALSE(exists(self->dfd, "t/d1/f0"));
	ASSERT_FALSE(exists(self->dfd, "t/d1/d0"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_F(rrm, unreadable_continue)
{
	setup_perm(_metadata, self->dfd, self->base);
	/* nobody can't even read this one */
	ASSERT_EQ(fchmodat(self->dfd, "t/d1/ro", 0, 0), 0);
	ASSERT_EQ(run_as_nobody(self->dfd, "t", RECURSIVE_RM_CONTINUE), -EACCES);
	ASSERT_TRUE(exists(self->dfd, "t/d1/ro/f0"));
	ASSERT_FALSE(exists(self->dfd, "t/d2"));
	ASSERT_FALSE(exists(self->dfd, "t/d1/f9"));
	ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

struct creator {
	int dfd;
	bool stop;
	unsigned long created;
};

static void *creator_fn(void *arg)
{
	struct creator *c = arg;
	char name[64];
	unsigned long i = 0;

	while (!__atomic_load_n(&c->stop, __ATOMIC_RELAXED)) {
		snprintf(name, sizeof(name), "t/d%lu/new%lu", i % 8, i);
		if (!touch(c->dfd, name))
			c->created++;
		snprintf(name, sizeof(name), "t/d%lu/d1/newdir%lu", i % 8, i);
		mkdirat(c->dfd, name, 0755);
		i++;
	}
	return NULL;
}

TEST_F(rrm, concurrent_create)
{
	struct creator c = { .dfd = self->dfd };
	pthread_t thread;
	int ret, i;

	for (i = 0; i < 20; i++) {
		ASSERT_EQ(make_tree(self->dfd, "t", 2, 8, 50), 0);
		__atomic_store_n(&c.stop, false, __ATOMIC_RELAXED);
		ASSERT_EQ(pthread_create(&thread, NULL, creator_fn, &c), 0);
		ret = rrm(self->dfd, "t", i & 1 ? RECURSIVE_RM_CONTINUE : 0);
		__atomic_store_n(&c.stop, true, __ATOMIC_RELAXED);
		pthread_join(thread, NULL);
		ASSERT_TRUE(ret == 0 || ret == -ENOTEMPTY || ret == -ENOENT) {
			TH_LOG("unexpected error %d", ret);
		}
		if (exists(self->dfd, "t"))
			ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
	}
	TH_LOG("created %lu files during removals", c.created);
}

TEST_F(rrm, fatal_signal)
{
	int status;
	pid_t pid;

	ASSERT_EQ(make_tree(self->dfd, "t", 2, 30, 200), 0);
	pid = fork();
	ASSERT_GE(pid, 0);
	if (!pid) {
		rrm(self->dfd, "t", 0);
		_exit(0);
	}
	usleep(1000);
	kill(pid, SIGKILL);
	ASSERT_EQ(waitpid(pid, &status, 0), pid);
	ASSERT_TRUE(WIFSIGNALED(status) || WIFEXITED(status));
	if (exists(self->dfd, "t"))
		ASSERT_EQ(rrm(self->dfd, "t", 0), 0);
}

TEST_HARNESS_MAIN
