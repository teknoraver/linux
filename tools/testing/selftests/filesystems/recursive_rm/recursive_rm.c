// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal recursive_rm() caller, to compare against rm -rf.
 *
 *	recursive_rm [-m] [-c] DIR...
 *
 *	-m	RECURSIVE_RM_FOLLOW_MOUNTS
 *	-c	RECURSIVE_RM_CONTINUE
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __NR_recursive_rm
#define __NR_recursive_rm 473
#endif
#ifndef RECURSIVE_RM_FOLLOW_MOUNTS
#define RECURSIVE_RM_FOLLOW_MOUNTS	0x0001
#endif
#ifndef RECURSIVE_RM_CONTINUE
#define RECURSIVE_RM_CONTINUE		0x0002
#endif

int main(int argc, char *argv[])
{
	unsigned int flags = 0;
	int opt, ret = 0;

	while ((opt = getopt(argc, argv, "mc")) != -1) {
		switch (opt) {
		case 'm':
			flags |= RECURSIVE_RM_FOLLOW_MOUNTS;
			break;
		case 'c':
			flags |= RECURSIVE_RM_CONTINUE;
			break;
		default:
			fprintf(stderr, "usage: %s [-m] [-c] DIR...\n", argv[0]);
			return 2;
		}
	}

	for (; optind < argc; optind++) {
		if (syscall(__NR_recursive_rm, AT_FDCWD, argv[optind], flags)) {
			perror(argv[optind]);
			ret = 1;
		}
	}
	return ret;
}
