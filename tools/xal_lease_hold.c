/**
 * xal_lease_hold -- hold a file's extents under XAL_WATCHMODE_READ_LEASE
 * ======================================================================
 *
 * Opens the FIEMAP backend in XAL_WATCHMODE_READ_LEASE, indexes, and acquires the extents of
 * <file> with xal_extents_acquire(), which takes a read lease on it. This is a test aid: it lets a
 * test check that a writer of <file> waits while the extents are held and that the extents still
 * hold the file's data meanwhile.
 *
 * Usage: xal_lease_hold [--no-recheck] [--max <n>] [--batch <n>] [--exhaust]
 *                       [--attach | --attach-rw [--write-own] [--by-handle [--fill <offset>]
 *                       [--punch <offset>]]] [--map-first] [--hold-open]
 *                       [--no-index [--cycles <n> [--other <file2>]]] [--link <file2>]
 *                       [--probe | --shm | --thread | --fork | --orphan | --idle <file2> |
 *                        --sweep] <dev_uri> <mountpoint> <file>
 *
 * --no-recheck sets xal_opts.lease_no_recheck, --max xal_opts.lease_max and --batch
 * xal_opts.lease_fiemap_batch. A failed open prints OPEN err=<err>. --attach opens <file>
 * read-only, --attach-rw read-write, and hands the descriptor to xal_extents_attach_fd() before
 * anything else, printing ATTACH err=<err> lease=<F_GETLEASE of it>; on an error, --probe exits
 * there and the other modes fail. --map-first, between that open and the attach, acquires and
 * releases <file> under a lease of xal's own, printing MAPPED err=<err>, and after the attach
 * prints LEASES=<leases on <file> in /proc/locks>. After xal_close() it prints CLOSED
 * lease=<F_GETLEASE> fd_open=<1 if the descriptor is still open>. --write-own, before LEASE_READY,
 * writes "W" at offset 0 through the descriptor, printing WROTE err=<err> lease=<F_GETLEASE>
 * byte=<the file's first byte as read through it>. --by-handle opens the descriptor to attach with
 * XFS_IOC_OPEN_BY_HANDLE and O_DIRECT, so that changes through it leave the ctime alone. Before
 * LEASE_READY, --fill then writes 4 KiB of "F" at <offset> and --punch punches 4 KiB out there,
 * printing CHANGED err=<err> ctime_kept=<1 if the ctime is the same>.
 * With --idle, IDLE_DONE lease=<F_GETLEASE>
 * evicted=<n> follows the idle files. With an attached descriptor, --probe also prints DETACH_HELD
 * err=<err> for a detach between the acquire and the release, then, with --link <file2>, a hard
 * link of <file>, breaks the lease with its own O_NONBLOCK open for writing, prints BROKEN
 * revoked=<n> once xal has revoked it and ATTACH_LINK err=<err> for attaching the descriptor to
 * <file2>; then ATTACH_AGAIN err=<err> for attaching it again, ATTACH_DUP err=<err> for attaching a
 * dup() of it, DETACH err=<err> lease=<F_GETLEASE> fd_open=<n>, ATTACH_AFTER_DETACH err=<err>
 * lease=<F_GETLEASE> for attaching it after that, and DETACH_VALID err=<err> lease=<F_GETLEASE>
 * fd_open=<n> for detaching it with the lease held.
 * On a handle with an index it also prints, after DETACH, ATTACH_NO_INODE err=<err> for attaching
 * the descriptor without an inode.
 * --no-index, with --attach or --attach-rw, skips xal_index() and attaches without an inode, using
 * the one xal_extents_attach_fd() returns. --probe then also prints INDEX err=<what xal_index()
 * returned with the file attached> and INODE_PATH err=<what xal_inode_path() returned for the
 * inode> first, and after DETACH, ACQUIRE_DETACHED err=<err> for an acquire and ATTACH_INODE
 * err=<err> for an attach with the inode. At the end it prints ATTACH_XDEV err=<err> for attaching
 * /proc/self/exe, a file of another filesystem. With --cycles <n> it then attaches, acquires,
 * releases and detaches <file> n times, together with <file2> if --other <file2> is given, and
 * prints CYCLES n=<n> failed=<n> err=<first error> inodes=<highest index of an inode returned,
 * plus one> extents=<highest end of the extents handed out, as an index into the pool>. With
 * --attach-rw it then writes four more blocks with holes between them while <file> is held,
 * acquires it again, and attaches it once more after cutting it back to its first block, printing
 * GROW err=<first error> extents=<n>,<n>,<n> idx=<i>,<i>,<i>, the number and the index of the
 * extents at the three acquires. Last come INDEX_DETACHED err=<what xal_index() returned with
 * nothing attached> and ATTACH_AFTER_INDEX err=<err> for an attach without an inode after it.
 * With --hold-open, INDEX_AFTER_FAILED err=<what xal_index() returned after the failed attach>
 * comes before ATTACH_RETRY.
 * --hold-open opens <file> read-only before the attach and closes it after, printing ATTACH_RETRY
 * err=<err> lease=<F_GETLEASE> for attaching again if the attach failed. --exhaust opens
 * /dev/null until no descriptor is left, after the extents are held, and acquires no more. Without
 * a mode option, prints once the extents are held:
 *   LEASE_READY pid=<pid> byte=<device byte offset of the first extent> extents=<n>
 * then waits for SIGUSR1, releases the extents and prints RELEASED err=<what xal_extents_release()
 * returned>. It then acquires them again every 50 ms until that succeeds, which it can once the
 * writer has closed the file, and prints
 *   REACQUIRED byte=<device byte offset of the first extent> extents=<n>
 * and waits for SIGTERM or SIGINT before closing. It stops trying at an error other than -EAGAIN,
 * as -ESTALE when the indexed path no longer leads to <file>.
 *
 * --thread takes the first acquire on a thread that exits before LEASE_READY is printed, as a
 * caller's worker thread may. --idle also acquires and releases <file2>, or every file under it
 * if it is a directory, before LEASE_READY, so they are under a lease with no reader while <file>
 * is held.
 *
 * --probe acquires once, prints ACQUIRE err=<err> and, on success, one line per extent:
 *   EXTENT <i> byte=<device byte offset> bytes=<length> flag=<flag>
 * then releases twice, printing RELEASE err=<err> and RELEASE_AGAIN err=<err>, and exits. --shm
 * opens with a shm_name, prints OPEN err=<err> and exits. --fork acquires and releases, forks a
 * child that acquires, prints CHILD_ACQUIRE err=<err> and CHILD_STATS err=<what xal_lease_stats()
 * returned>, opens /dev/null 64 times, closes the handle and prints CHILD_FDS=<how many of those
 * are still open>/<how many it opened>, then prints PARENT_LEASE=<n>, the number of leases on
 * <file> listed in /proc/locks, and exits. --orphan acquires and releases, forks a child that
 * sleeps for 30 s, or until a signal, with the handle open, prints ORPHAN child=<pid> once fork()
 * has returned in the child, and exits without xal_close().
 *
 * --sweep takes <file> as a directory, acquires and releases every file under it in walk order,
 * then prints
 *   SWEEP files=<n> failed=<n> err=<first error> leases=<held by this process> evicted=<n>
 * and exits; leases is from /proc/locks and evicted from xal_lease_stats().
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <xfs/xfs.h>

#include <libxal.h>

static volatile sig_atomic_t g_release = 0;
static bool g_exhaust;
static volatile sig_atomic_t g_stop = 0;
static int g_attach = -1; ///< open() flags of --attach or --attach-rw
static int g_fd = -1;	  ///< The attached descriptor
static bool g_write_own;
static bool g_by_handle;
static long long g_fill = -1;  ///< --fill: offset, or -1
static long long g_punch = -1; ///< --punch: offset, or -1
static bool g_map_first;
static bool g_hold_open;
static bool g_no_index;
static unsigned long g_cycles;
static const char *g_other; ///< --other: a second file for --cycles

static void
on_signal(int signo)
{
	if (signo == SIGUSR1) {
		g_release = 1;
	} else {
		g_stop = 1;
	}
}

// Open path with XFS_IOC_OPEN_BY_HANDLE, which leaves the ctime alone on changes
static int
open_by_handle(const char *mountpoint, char *path, int flags)
{
	char handle[128];
	__u32 len = sizeof(handle);
	struct xfs_fsop_handlereq req = {.path = path, .ohandle = handle, .ohandlen = &len};
	int mfd, fd = -1, err = 0;

	mfd = open(mountpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (mfd < 0) {
		return -1;
	}
	if (!ioctl(mfd, XFS_IOC_PATH_TO_HANDLE, &req)) {
		req = (struct xfs_fsop_handlereq){
		    .oflags = flags, .ihandle = handle, .ihandlen = len};
		fd = ioctl(mfd, XFS_IOC_OPEN_BY_HANDLE, &req);
	}
	err = errno;
	close(mfd);
	errno = err;

	return fd;
}

// Fill or punch out 4 KiB at offset through the attached descriptor, and print the result
static void
change(long long offset, bool fill)
{
	struct stat before = {0}, after = {0};
	void *buf = NULL;
	int err = 0;

	fstat(g_fd, &before);
	if (fill) {
		err = -posix_memalign(&buf, 4096, 4096);
		if (!err) {
			ssize_t n;

			memset(buf, 'F', 4096);
			n = pwrite(g_fd, buf, 4096, offset);
			err = n == 4096 ? 0 : n < 0 ? -errno : -EIO;
		}
		free(buf);
	} else if (fallocate(g_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, offset, 4096)) {
		err = -errno;
	}
	fstat(g_fd, &after);
	printf("CHANGED err=%d ctime_kept=%d\n", err,
	       before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
		   before.st_ctim.tv_nsec == after.st_ctim.tv_nsec);
}

static uint64_t
first_byte(struct xal *xal, struct xal_extents *extents)
{
	if (!extents->count) {
		return 0;
	}

	return xal_extent_at(xal, extents->extent_idx)->start_block * xal_get_sb_blocksize(xal);
}

// xal_extents_attach_fd(); with --no-index without an inode, setting *inode on success
static int
attach(struct xal *xal, struct xal_inode **inode, int fd)
{
	if (g_no_index) {
		return xal_extents_attach_fd(xal, NULL, fd, inode);
	}

	return xal_extents_attach_fd(xal, *inode, fd, NULL);
}

// With --no-index and --attach-rw: the file outgrows its extent region while attached, and its
// first region goes to the next file of that size, here the file itself cut back
static void
probe_grow(struct xal *xal)
{
	uint32_t blocksize = xal_get_sb_blocksize(xal), n[3] = {0}, idx[3] = {0};
	struct xal_inode *inode = NULL;
	struct xal_extents *extents;
	struct stat st;
	int err;

	err = fstat(g_fd, &st) ? -errno : attach(xal, &inode, g_fd);
	for (int i = 0; i < 3 && !err; ++i) {
		err = xal_extents_acquire(xal, inode, &extents);
		if (err) {
			break;
		}
		n[i] = extents->count;
		idx[i] = extents->extent_idx;
		for (int block = 2; i == 0 && block <= 8; block += 2) {
			if (pwrite(g_fd, "G", 1, st.st_size + (off_t)block * blocksize) != 1) {
				err = -errno;
			}
		}
		// The release finds the write of the first round by the file's size and ctime
		xal_extents_release(xal, inode);
		if (i == 1 && !err) {
			err = xal_extents_detach_fd(xal, inode);
			if (!err && ftruncate(g_fd, st.st_size)) {
				err = -errno;
			}
			err = err ? err : attach(xal, &inode, g_fd);
		}
	}
	printf("GROW err=%d extents=%u,%u,%u idx=%u,%u,%u\n", err, n[0], n[1], n[2], idx[0], idx[1],
	       idx[2]);
	if (!err) {
		xal_extents_detach_fd(xal, inode);
	}
}

// The end of --probe with --no-index: what goes to the next file, and that no index is taken
static void
probe_no_index(struct xal *xal)
{
	struct xal_inode *inode = NULL;
	uint32_t inodes = 0, extents_end = 0;
	unsigned long failed = 0;
	int fd, other = -1, first = 0, err;

	fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
	err = fd < 0 ? -errno : attach(xal, &inode, fd);
	printf("ATTACH_XDEV err=%d\n", err);
	if (fd >= 0) {
		if (!err) {
			xal_extents_detach_fd(xal, inode);
		}
		close(fd);
	}

	if (g_other) {
		other = open(g_other, O_RDONLY | O_CLOEXEC);
	}
	for (unsigned long i = 0; i < g_cycles; ++i) {
		struct xal_inode *held[2] = {NULL, NULL};

		// With --other both files are attached at once, so that two inodes are in use
		err = attach(xal, &held[0], g_fd);
		if (!err && other >= 0) {
			err = attach(xal, &held[1], other);
		}
		for (int k = 0; k < 2 && held[k] && !err; ++k) {
			uint32_t idx = xal_inode_idx(xal, held[k]);
			struct xal_extents *extents;

			inodes = idx + 1 > inodes ? idx + 1 : inodes;
			err = xal_extents_acquire(xal, held[k], &extents);
			if (!err) {
				uint32_t end = extents->extent_idx + extents->count;

				extents_end = end > extents_end ? end : extents_end;
				err = xal_extents_release(xal, held[k]);
			}
		}
		for (int k = 0; k < 2 && held[k]; ++k) {
			xal_extents_detach_fd(xal, held[k]);
		}
		if (err) {
			first = first ? first : err;
			failed++;
		}
	}
	if (g_cycles) {
		printf("CYCLES n=%lu failed=%lu err=%d inodes=%u extents=%u\n", g_cycles, failed,
		       first, inodes, extents_end);
	}
	if (other >= 0) {
		close(other);
	}
	if (g_attach == O_RDWR) {
		probe_grow(xal);
	}

	printf("INDEX_DETACHED err=%d\n", xal_index(xal));
	err = attach(xal, &inode, g_fd);
	printf("ATTACH_AFTER_INDEX err=%d\n", err);
	if (!err) {
		xal_extents_detach_fd(xal, inode);
	}
}

static int
probe(struct xal *xal, struct xal_inode *inode, struct xal_inode *link)
{
	struct xal_extents *extents;
	uint32_t blocksize = xal_get_sb_blocksize(xal);
	struct xal_inode *other = inode;
	int err, dup_fd;

	if (g_no_index) {
		char path[XAL_INODE_PATH_MAXLEN + 1];

		printf("INDEX err=%d\n", xal_index(xal));
		printf("INODE_PATH err=%d\n", xal_inode_path(xal, inode, path, sizeof(path)));
	}
	err = xal_extents_acquire(xal, inode, &extents);
	printf("ACQUIRE err=%d\n", err);
	if (err) {
		return 0;
	}

	for (uint32_t i = 0; i < extents->count; ++i) {
		struct xal_extent *extent = xal_extent_at(xal, extents->extent_idx + i);

		printf("EXTENT %u byte=%" PRIu64 " bytes=%" PRIu64 " flag=0x%02x\n", i,
		       extent->start_block * blocksize, extent->nblocks * blocksize, extent->flag);
	}
	if (g_fd >= 0) {
		printf("DETACH_HELD err=%d\n", xal_extents_detach_fd(xal, inode));
	}
	printf("RELEASE err=%d\n", xal_extents_release(xal, inode));
	printf("RELEASE_AGAIN err=%d\n", xal_extents_release(xal, inode));
	if (g_fd < 0) {
		return 0;
	}

	if (link) {
		struct timespec tick = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
		struct xal_lease_stats before = {0}, after = {0};
		char path[XAL_INODE_PATH_MAXLEN + 1];

		/* Broken, the lease leaves fd_map; the descriptor stays attached */
		xal_lease_stats(xal, &before);
		if (xal_inode_path(xal, inode, path, sizeof(path)) >= 0) {
			int fd = open(path, O_WRONLY | O_NONBLOCK);

			if (fd >= 0) {
				close(fd);
			}
		}
		for (int i = 0; i < 200 && after.revoked == before.revoked; ++i) {
			nanosleep(&tick, NULL);
			xal_lease_stats(xal, &after);
		}
		printf("BROKEN revoked=%" PRIu64 "\n", after.revoked - before.revoked);
		printf("ATTACH_LINK err=%d\n", xal_extents_attach_fd(xal, link, g_fd, NULL));
	}
	printf("ATTACH_AGAIN err=%d\n", attach(xal, &other, g_fd));
	dup_fd = dup(g_fd);
	printf("ATTACH_DUP err=%d\n", attach(xal, &other, dup_fd));
	close(dup_fd);
	err = xal_extents_detach_fd(xal, inode);
	printf("DETACH err=%d lease=%d fd_open=%d\n", err, fcntl(g_fd, F_GETLEASE),
	       fcntl(g_fd, F_GETFD) >= 0);
	if (g_no_index) {
		printf("ACQUIRE_DETACHED err=%d\n", xal_extents_acquire(xal, inode, &extents));
		printf("ATTACH_INODE err=%d\n", xal_extents_attach_fd(xal, inode, g_fd, NULL));
	} else {
		printf("ATTACH_NO_INODE err=%d\n", xal_extents_attach_fd(xal, NULL, g_fd, &other));
	}
	err = attach(xal, &inode, g_fd);
	printf("ATTACH_AFTER_DETACH err=%d lease=%d\n", err, fcntl(g_fd, F_GETLEASE));
	if (!err) {
		err = xal_extents_detach_fd(xal, inode);
		printf("DETACH_VALID err=%d lease=%d fd_open=%d\n", err, fcntl(g_fd, F_GETLEASE),
		       fcntl(g_fd, F_GETFD) >= 0);
	}
	if (g_no_index) {
		probe_no_index(xal);
	}

	return 0;
}

/* Leases on the inode, as /proc/locks lists them: "1: LEASE ACTIVE READ <pid> <maj:min:ino> ..." */
static int
count_leases(uint64_t ino)
{
	char line[256], suffix[32];
	FILE *f = fopen("/proc/locks", "r");
	int n = 0;

	if (!f) {
		return -1;
	}
	snprintf(suffix, sizeof(suffix), ":%" PRIu64 " ", ino);
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "LEASE") && strstr(line, suffix)) {
			n++;
		}
	}
	fclose(f);

	return n;
}

static int
fork_probe(struct xal *xal, struct xal_inode *inode)
{
	struct xal_extents *extents;
	int err, status;
	pid_t pid;

	err = xal_extents_acquire(xal, inode, &extents);
	if (err) {
		fprintf(stderr, "FAILED: xal_extents_acquire(); err(%d)\n", err);
		return 1;
	}
	xal_extents_release(xal, inode);
	fflush(stdout);

	pid = fork();
	if (pid < 0) {
		return 1;
	}
	if (!pid) {
		struct xal_lease_stats stats;
		int fds[64], opened = 0, open_fds = 0;

		printf("CHILD_ACQUIRE err=%d\n", xal_extents_acquire(xal, inode, &extents));
		printf("CHILD_STATS err=%d\n", xal_lease_stats(xal, &stats));
		fflush(stdout);
		/* These reuse the numbers of the descriptors the fork handler closed */
		for (int i = 0; i < 64; ++i) {
			fds[i] = open("/dev/null", O_RDONLY);
			opened += fds[i] >= 0;
		}
		xal_close(xal);
		for (int i = 0; i < 64; ++i) {
			open_fds += fds[i] >= 0 && fcntl(fds[i], F_GETFD) >= 0;
		}
		printf("CHILD_FDS=%d/%d\n", open_fds, opened);
		fflush(stdout);
		_exit(0);
	}
	waitpid(pid, &status, 0);

	printf("PARENT_LEASE=%d\n", count_leases(inode->ino));

	return 0;
}

static int
orphan(struct xal *xal, struct xal_inode *inode)
{
	struct xal_extents *extents;
	int err, ready[2];
	pid_t pid;
	char c;

	err = xal_extents_acquire(xal, inode, &extents);
	if (err) {
		fprintf(stderr, "FAILED: xal_extents_acquire(); err(%d)\n", err);
		return 1;
	}
	xal_extents_release(xal, inode);
	fflush(stdout);

	if (pipe(ready)) {
		return 1;
	}
	pid = fork();
	if (pid < 0) {
		return 1;
	}
	if (!pid) {
		sigset_t set;

		/* fork() has returned, so the fork handlers have run */
		sigemptyset(&set);
		sigaddset(&set, SIGUSR1);
		sigaddset(&set, SIGTERM);
		sigaddset(&set, SIGINT);
		sigprocmask(SIG_UNBLOCK, &set, NULL);
		if (write(ready[1], "", 1) == 1) {
			sleep(30);
		}
		_exit(0);
	}
	close(ready[1]);
	if (read(ready[0], &c, 1) != 1) {
		return 1;
	}
	printf("ORPHAN child=%d\n", (int)pid);
	fflush(stdout);
	_exit(0);
}

/* Leases held by this process, as /proc/locks lists them */
static int
count_own_leases(void)
{
	char line[256], pid[32];
	FILE *f = fopen("/proc/locks", "r");
	int n = 0;

	if (!f) {
		return -1;
	}
	snprintf(pid, sizeof(pid), " %d ", (int)getpid());
	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, "LEASE") && strstr(line, pid)) {
			n++;
		}
	}
	fclose(f);

	return n;
}

struct sweep_args {
	uint32_t files;
	uint32_t failed;
	int err;
};

static int
sweep_one(struct xal *xal, struct xal_inode *inode, void *cb_args, int level)
{
	struct sweep_args *a = cb_args;
	struct xal_extents *extents;
	int err;

	(void)level;
	if (!xal_inode_is_file(inode)) {
		return 0;
	}

	a->files++;
	err = xal_extents_acquire(xal, inode, &extents);
	if (!err) {
		err = xal_extents_release(xal, inode);
	}
	if (err && !a->failed++) {
		a->err = err;
	}

	return 0;
}

static int
sweep(struct xal *xal, struct xal_inode *dir)
{
	struct sweep_args a = {0};
	struct xal_lease_stats stats = {0};

	xal_walk(xal, dir, sweep_one, &a);
	xal_lease_stats(xal, &stats);
	printf("SWEEP files=%u failed=%u err=%d leases=%d evicted=%" PRIu64 "\n", a.files, a.failed,
	       a.err, count_own_leases(), stats.evicted);

	return 0;
}

struct acquire_args {
	struct xal *xal;
	struct xal_inode *inode;
	struct xal_extents *extents;
	int err;
};

static void *
acquire_thread(void *arg)
{
	struct acquire_args *a = arg;

	a->err = xal_extents_acquire(a->xal, a->inode, &a->extents);

	return NULL;
}

static int
hold(struct xal *xal, struct xal_inode *inode, struct xal_inode *idle, bool on_thread,
     const sigset_t *orig)
{
	struct timespec retry = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};
	struct acquire_args a = {.xal = xal, .inode = inode};
	struct xal_extents *extents;
	int err;

	if (idle && !xal_inode_is_file(idle)) {
		struct sweep_args s = {0};

		xal_walk(xal, idle, sweep_one, &s);
		if (s.failed) {
			fprintf(stderr, "FAILED: sweep of idle; err(%d)\n", s.err);
			return 1;
		}
	} else if (idle) {
		err = xal_extents_acquire(xal, idle, &extents);
		if (err) {
			fprintf(stderr, "FAILED: xal_extents_acquire(idle); err(%d)\n", err);
			return 1;
		}
		xal_extents_release(xal, idle);
	}
	if (idle && g_fd >= 0) {
		struct xal_lease_stats stats = {0};

		xal_lease_stats(xal, &stats);
		printf("IDLE_DONE lease=%d evicted=%" PRIu64 "\n", fcntl(g_fd, F_GETLEASE),
		       stats.evicted);
	}

	if (on_thread) {
		pthread_t t;

		if (pthread_create(&t, NULL, acquire_thread, &a) || pthread_join(t, NULL)) {
			fprintf(stderr, "FAILED: acquire thread\n");
			return 1;
		}
	} else {
		acquire_thread(&a);
	}
	err = a.err;
	extents = a.extents;
	if (err) {
		fprintf(stderr, "FAILED: xal_extents_acquire(); err(%d)\n", err);
		return 1;
	}
	if (g_write_own) {
		char byte = '?';

		err = pwrite(g_fd, "W", 1, 0) == 1 ? 0 : -errno;
		if (pread(g_fd, &byte, 1, 0) != 1) {
			byte = '?';
		}
		printf("WROTE err=%d lease=%d byte=%c\n", err, fcntl(g_fd, F_GETLEASE), byte);
	}
	if (g_fill >= 0) {
		change(g_fill, true);
	}
	if (g_punch >= 0) {
		change(g_punch, false);
	}
	/* Left open, so that nothing is free when the lease is broken and released */
	while (g_exhaust && open("/dev/null", O_RDONLY) >= 0) {
		;
	}
	printf("LEASE_READY pid=%d byte=%" PRIu64 " extents=%u\n", (int)getpid(),
	       first_byte(xal, extents), extents->count);
	fflush(stdout);

	while (!g_release && !g_stop) {
		sigsuspend(orig);
	}
	err = xal_extents_release(xal, inode);
	printf("RELEASED err=%d\n", err);
	fflush(stdout);

	for (int i = 0; i < 600 && !g_stop && !g_exhaust; ++i) {
		err = xal_extents_acquire(xal, inode, &extents);
		if (!err) {
			printf("REACQUIRED byte=%" PRIu64 " extents=%u\n", first_byte(xal, extents),
			       extents->count);
			fflush(stdout);
			xal_extents_release(xal, inode);
			break;
		}
		if (err != -EAGAIN) {
			break;
		}
		nanosleep(&retry, NULL);
	}
	if (err && !g_exhaust) {
		fprintf(stderr, "FAILED: re-acquire; err(%d)\n", err);
	}
	err = g_exhaust ? 0 : err;

	while (!g_stop) {
		sigsuspend(orig);
	}

	return err ? 1 : 0;
}

int
main(int argc, char *argv[])
{
	static const struct option longopts[] = {
	    {"probe", no_argument, NULL, 'p'},
	    {"shm", no_argument, NULL, 's'},
	    {"thread", no_argument, NULL, 't'},
	    {"fork", no_argument, NULL, 'f'},
	    {"orphan", no_argument, NULL, 'o'},
	    {"idle", required_argument, NULL, 'i'},
	    {"sweep", no_argument, NULL, 'w'},
	    {"no-recheck", no_argument, NULL, 'r'},
	    {"max", required_argument, NULL, 'm'},
	    {"batch", required_argument, NULL, 'b'}, // xal_opts.lease_fiemap_batch
	    {"exhaust", no_argument, NULL, 'x'},
	    {"attach", no_argument, NULL, 'a'},
	    {"attach-rw", no_argument, NULL, 'A'},
	    {"write-own", no_argument, NULL, 'W'},
	    {"by-handle", no_argument, NULL, 'B'},
	    {"fill", required_argument, NULL, 'F'},
	    {"punch", required_argument, NULL, 'P'},
	    {"map-first", no_argument, NULL, 'M'},
	    {"hold-open", no_argument, NULL, 'H'},
	    {"link", required_argument, NULL, 'L'},
	    {"no-index", no_argument, NULL, 'N'},
	    {"cycles", required_argument, NULL, 'C'},
	    {"other", required_argument, NULL, 'O'},
	    {NULL, 0, NULL, 0},
	};
	struct xal_opts opts = {0};
	struct sigaction sa = {0};
	sigset_t block, orig;
	struct xal_inode *inode = NULL, *idle = NULL, *link = NULL;
	char *idle_path = NULL, *link_path = NULL;
	struct xal *xal;
	int c, mode = 0, err, ret;

	/* Line by line, so that a test sees what was printed before a crash */
	setvbuf(stdout, NULL, _IOLBF, 0);
	while ((c = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
		if (c == 'r') {
			opts.lease_no_recheck = 1;
			continue;
		}
		if (c == 'm') {
			opts.lease_max = strtoul(optarg, NULL, 0);
			continue;
		}
		if (c == 'b') {
			opts.lease_fiemap_batch = strtoul(optarg, NULL, 0);
			continue;
		}
		if (c == 'x') {
			g_exhaust = true;
			continue;
		}
		if (c == 'a' || c == 'A') {
			g_attach = c == 'a' ? O_RDONLY : O_RDWR;
			continue;
		}
		if (c == 'W') {
			g_write_own = true;
			continue;
		}
		if (c == 'B') {
			g_by_handle = true;
			continue;
		}
		if (c == 'F') {
			g_fill = strtoll(optarg, NULL, 0);
			continue;
		}
		if (c == 'P') {
			g_punch = strtoll(optarg, NULL, 0);
			continue;
		}
		if (c == 'M') {
			g_map_first = true;
			continue;
		}
		if (c == 'H') {
			g_hold_open = true;
			continue;
		}
		if (c == 'L') {
			link_path = optarg;
			continue;
		}
		if (c == 'N') {
			g_no_index = true;
			continue;
		}
		if (c == 'C') {
			g_cycles = strtoul(optarg, NULL, 0);
			continue;
		}
		if (c == 'O') {
			g_other = optarg;
			continue;
		}
		if (c == '?' || mode) {
			mode = '?';
			break;
		}
		mode = c;
		if (c == 'i') {
			idle_path = optarg;
		}
	}
	// Without an index there is one inode, the attached file's
	if (g_no_index &&
	    (g_attach < 0 || g_map_first || link_path || mode == 'i' || mode == 'w')) {
		mode = '?';
	}
	if (((g_fill >= 0 || g_punch >= 0) && !g_by_handle) ||
	    (g_by_handle && g_attach != O_RDWR)) {
		mode = '?';
	}
	if (mode == '?' || argc - optind != 3 || (g_write_own && g_attach != O_RDWR)) {
		fprintf(stderr,
			"Usage: %s [--no-recheck] [--max <n>] [--batch <n>] [--exhaust] "
			"[--attach | --attach-rw [--write-own] [--by-handle [--fill <offset>] "
			"[--punch <offset>]]] [--map-first] [--hold-open] "
			"[--no-index [--cycles <n> [--other <file2>]]] [--link <file2>] "
			"[--probe | --shm | --thread | --fork | --orphan | --idle <file2> | "
			"--sweep] "
			"<dev_uri> <mountpoint> <file>\n",
			argv[0]);
		return 2;
	}
	argv += optind;

	// Blocked so that only hold(), where it waits for them, and orphan()'s child take these
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR1, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigemptyset(&block);
	sigaddset(&block, SIGUSR1);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGINT);
	sigprocmask(SIG_BLOCK, &block, &orig);

	opts.be = XAL_BACKEND_FIEMAP;
	opts.watch_mode = XAL_WATCHMODE_READ_LEASE;
	opts.mountpoint = argv[1];
	if (mode == 's') {
		opts.shm_name = "/xal_lease_hold_test";
	}

	err = xal_open_from_uri(argv[0], &xal, &opts);
	if (mode == 's') {
		printf("OPEN err=%d\n", err);
		if (!err) {
			xal_close(xal);
		}
		return 0;
	}
	if (err) {
		printf("OPEN err=%d\n", err);
		fprintf(stderr, "FAILED: xal_open_from_uri(); err(%d)\n", err);
		return 1;
	}

	err = g_no_index ? 0 : xal_index(xal);
	if (!err && !g_no_index) {
		err = xal_get_inode(xal, argv[2], &inode);
	}
	if (!err && idle_path) {
		err = xal_get_inode(xal, idle_path, &idle);
	}
	if (!err && link_path) {
		err = xal_get_inode(xal, link_path, &link);
	}
	if (err) {
		fprintf(stderr, "FAILED: xal_index() or xal_get_inode(); err(%d)\n", err);
		xal_close(xal);
		return 1;
	}

	if (g_attach >= 0) {
		int open_err, held = -1;

		if (g_by_handle) {
			g_fd = open_by_handle(argv[1], argv[2], g_attach | O_DIRECT | O_CLOEXEC);
		} else {
			g_fd = open(argv[2], g_attach | O_CLOEXEC);
		}
		open_err = g_fd < 0 ? -errno : 0;
		if (g_hold_open) {
			held = open(argv[2], O_RDONLY | O_CLOEXEC);
		}
		if (g_map_first) {
			struct xal_extents *extents;

			err = xal_extents_acquire(xal, inode, &extents);
			printf("MAPPED err=%d\n", err ? err : xal_extents_release(xal, inode));
		}
		err = open_err ? open_err : attach(xal, &inode, g_fd);
		printf("ATTACH err=%d lease=%d\n", err, g_fd < 0 ? -1 : fcntl(g_fd, F_GETLEASE));
		if (held >= 0) {
			if (err && g_no_index) {
				printf("INDEX_AFTER_FAILED err=%d\n", xal_index(xal));
			}
			close(held);
			if (err && !open_err) {
				err = attach(xal, &inode, g_fd);
				printf("ATTACH_RETRY err=%d lease=%d\n", err,
				       fcntl(g_fd, F_GETLEASE));
			}
		}
		if (g_map_first) {
			printf("LEASES=%d\n", count_leases(inode->ino));
		}
		fflush(stdout);
		if (err) {
			xal_close(xal);
			return mode == 'p' ? 0 : 1;
		}
	}

	if (mode == 'p') {
		ret = probe(xal, inode, link);
	} else if (mode == 'f') {
		ret = fork_probe(xal, inode);
	} else if (mode == 'o') {
		ret = orphan(xal, inode);
	} else if (mode == 'w') {
		ret = sweep(xal, inode);
	} else {
		ret = hold(xal, inode, idle, mode == 't', &orig);
	}

	xal_close(xal);
	if (g_fd >= 0) {
		printf("CLOSED lease=%d fd_open=%d\n", fcntl(g_fd, F_GETLEASE),
		       fcntl(g_fd, F_GETFD) >= 0);
		close(g_fd);
	}

	return ret;
}
