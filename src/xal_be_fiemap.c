#define _GNU_SOURCE
#include <asm-generic/errno.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <khash.h>
#include <libxal.h>
#include <libxnvme.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <xal.h>
#include <xal_be_fiemap.h>
#include <xal_be_fiemap_inotify.h>
#include <xal_be_fiemap_lease.h>
#include <xal_odf.h>
#include <xfs/xfs.h>

KHASH_MAP_INIT_STR(path_to_inode, struct xal_inode *)

/** Max length of a "<dir>/<entry>" path assembled under the shadow directory. */
#define XAL_SNAPSHOT_ENTRY_MAXLEN (XAL_PATH_MAXLEN + 64)
/** Times read_fiemap() maps a file whose mapping keeps growing before it gives up. */
#define XAL_FIEMAP_ATTEMPTS 8
// Elements the pools of a read-lease handle grow by, so that not every claim is an mprotect().
#define XAL_LEASE_POOL_GROWBY 65536

/**
 * Insert the given path into the path-to-inode map
 *
 * The map keys are assembled paths, not pointers into the inode pool, so the map owns a copy of
 * the given path. Use path_map_clear() / path_map_destroy() to release them.
 */
static int
path_map_insert(khash_t(path_to_inode) * map, const char *path, struct xal_inode *inode)
{
	khiter_t iter;
	char *key;
	int err;

	key = strdup(path);
	if (!key) {
		XAL_DEBUG("FAILED: strdup(); errno(%d)", errno);
		return -ENOMEM;
	}

	iter = kh_put(path_to_inode, map, key, &err);
	if (err < 0) {
		XAL_DEBUG("FAILED: kh_put(%s); err(%d)", path, err);
		free(key);
		return -ENOMEM;
	}
	if (err == 0) { ///< The path is already mapped; keep the key already in the map
		free(key);
	}

	kh_value(map, iter) = inode;

	return 0;
}

static void
path_map_clear(khash_t(path_to_inode) * map)
{
	if (!map) {
		return;
	}

	for (khiter_t iter = kh_begin(map); iter != kh_end(map); ++iter) {
		if (kh_exist(map, iter)) {
			free((char *)kh_key(map, iter));
		}
	}

	kh_clear(path_to_inode, map);
}

static void
path_map_destroy(khash_t(path_to_inode) * map)
{
	if (!map) {
		return;
	}

	path_map_clear(map);
	kh_destroy(path_to_inode, map);
}

/**
 * Reflink-snapshot state (XAL_WATCHMODE_REFLINK_SNAPSHOT).
 *
 * Every regular file the walk visits is cloned into a private shadow directory; the clone's inode
 * keeps the shared blocks allocated, so extents captured from it survive writes to the origin
 * (which divert via CoW). Clones live until the next xal_index() or xal_close(), whichever comes
 * first. See enum xal_watchmode for what that guarantees a reader.
 */
struct xal_reflink {
	char *dir;	  ///< Shadow directory holding the clones: <mountpoint>/.xal_snapshot.<pid>
	bool dir_created; ///< The shadow directory is created lazily on the first clone
};

/**
 * Set or clear the immutable inode flag (FS_IMMUTABLE_FL) on an open fd. Requires
 * CAP_LINUX_IMMUTABLE; the fd need not be writable (immutable permits read-open).
 */
static int
reflink_chattr_immutable(int fd, bool enable)
{
	int attr;

	if (ioctl(fd, FS_IOC_GETFLAGS, &attr) < 0) {
		return -errno;
	}

	if (enable) {
		attr |= FS_IMMUTABLE_FL;
	} else {
		attr &= ~FS_IMMUTABLE_FL;
	}

	if (ioctl(fd, FS_IOC_SETFLAGS, &attr) < 0) {
		return -errno;
	}

	return 0;
}

/**
 * Remove the (flat) shadow directory and every clone within it. Clones are immutable, so the flag
 * is cleared before each unlink (may_delete refuses immutable inodes).
 */
static void
reflink_dir_purge(const char *dir)
{
	struct dirent *entry;
	DIR *d;

	d = opendir(dir);
	if (!d) {
		return;
	}

	while ((entry = readdir(d))) {
		char path[XAL_SNAPSHOT_ENTRY_MAXLEN]; // holds <dir>/<clone-name>
		int fd;

		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) {
			continue;
		}
		if (snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name) >=
		    (int)sizeof(path)) {
			XAL_DEBUG("FAILED: clone path truncated under dir(%s); skipping", dir);
			continue;
		}

		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			int cerr = reflink_chattr_immutable(fd, false);

			if (cerr) {
				XAL_DEBUG(
				    "WARNING: could not clear immutable on clone(%s); err(%d); the "
				    "unlink below will likely fail",
				    path, cerr);
			}
			close(fd);
		}
		if (unlink(path) && errno != ENOENT) {
			XAL_DEBUG("FAILED: unlink(%s); errno(%d); clone may be left behind", path,
				  errno);
		}
	}

	closedir(d);
	rmdir(dir);
}

/**
 * Remove every reflink shadow directory under @mountpoint, including those left by a crashed prior
 * run of any pid, so orphaned immutable clones do not accumulate. Assumes a single xal instance per
 * mount; a concurrent instance's live snapshot on the same mount would be swept too.
 */
static void
reflink_sweep_orphans(const char *mountpoint)
{
	struct dirent *entry;
	char own[64];
	DIR *d;

	d = opendir(mountpoint);
	if (!d) {
		return;
	}

	// This process's own shadow dir basename; a re-index sweeps it and that is expected.
	snprintf(own, sizeof(own), "%s%d", XAL_SNAPSHOT_PREFIX, (int)getpid());

	while ((entry = readdir(d))) {
		char dir[XAL_SNAPSHOT_ENTRY_MAXLEN];

		if (strncmp(entry->d_name, XAL_SNAPSHOT_PREFIX, sizeof(XAL_SNAPSHOT_PREFIX) - 1)) {
			continue;
		}
		if (snprintf(dir, sizeof(dir), "%s/%s", mountpoint, entry->d_name) >=
		    (int)sizeof(dir)) {
			XAL_DEBUG(
			    "FAILED: shadow dir path truncated under mountpoint(%s); skipping",
			    mountpoint);
			continue;
		}

		// Any dir that is not our own is a genuine residual: a crashed prior run or a
		// concurrent live instance on this mount.
		if (strcmp(entry->d_name, own) != 0) {
			XAL_DEBUG("WARNING: residual shadow directory(%s); prior crash or another "
				  "live instance on this mount?",
				  dir);
		}
		reflink_dir_purge(dir);
	}

	closedir(d);
}

/**
 * Lazily create a fresh shadow directory, clearing any stale leftover from a prior crash.
 */
static int
reflink_dir_prepare(struct xal_reflink *rl)
{
	reflink_dir_purge(rl->dir);

	if (mkdir(rl->dir, 0700)) {
		XAL_DEBUG("FAILED: mkdir(%s); errno(%d)", rl->dir, errno);
		return -errno;
	}
	rl->dir_created = true;

	return 0;
}

/**
 * Reflink-clone the file open at @origin_fd into the shadow directory.
 *
 * FICLONE write-and-waits the origin under the iolock and resolves delalloc to real blocks before
 * sharing, so no explicit fsync is needed for the clone's FIEMAP to see true physical extents.
 * The clone is left on-disk (its inode pins the blocks); @clone_fd is only needed to FIEMAP it.
 *
 * One clone per inode instance, named "<ino>.<gen>": a hardlink reuses the existing clone, and the
 * generation keeps a recycled inode number from colliding with an earlier instance.
 */
static int
reflink_clone_file(struct xal_be_fiemap *be, const char *path, int origin_fd, int *clone_fd)
{
	struct xal_reflink *rl = be->reflink;
	char clone_path[XAL_SNAPSHOT_ENTRY_MAXLEN];
	struct stat sb;
	int cfd, err, gen = 0;

	if (!rl->dir_created) {
		err = reflink_dir_prepare(rl);
		if (err) {
			return err;
		}
	}

	// No explicit fsync: FICLONE (xfs_reflink_remap_prep -> __generic_remap_file_range_prep)
	// does filemap_write_and_wait_range on the source under the iolock, writing back the
	// origin's dirty pages and resolving delalloc to real blocks before sharing -- exactly what
	// the clone's FIEMAP needs. Device-flush durability is unneeded for the live raw-read
	// model.

	// Name the clone "<ino>.<gen>". The inode number is the primary key ("find <mnt> -inum
	// <ino>" maps a clone back to its current origin); the generation number distinguishes
	// inode instances so a recycled inode -- freed and reallocated to a different file during
	// the walk
	// -- gets a fresh clone instead of being mistaken for the earlier one.
	if (fstat(origin_fd, &sb)) {
		XAL_DEBUG("FAILED: fstat(origin); errno(%d)", errno);
		return -errno;
	}
	if (ioctl(origin_fd, FS_IOC_GETVERSION, &gen)) {
		XAL_DEBUG("FAILED: FS_IOC_GETVERSION(origin); errno(%d)", errno);
		return -errno;
	}

	if (snprintf(clone_path, sizeof(clone_path), "%s/%llu.%u", rl->dir,
		     (unsigned long long)sb.st_ino, (unsigned)gen) >= (int)sizeof(clone_path)) {
		XAL_DEBUG("FAILED: clone path truncated under dir(%s)", rl->dir);
		return -ENAMETOOLONG;
	}

	// One clone per inode instance. EEXIST means this (ino, gen) was already cloned this run --
	// a hardlink to the same inode -- so reuse the existing (already immutable) clone instead
	// of cloning the same data again.
	cfd = open(clone_path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (cfd < 0) {
		if (errno == EEXIST) {
			cfd = open(clone_path, O_RDONLY);
			if (cfd < 0) {
				XAL_DEBUG("FAILED: open(%s); errno(%d)", clone_path, errno);
				return -errno;
			}
			XAL_DEBUG("INFO: reused clone for file(%s)", path);
			*clone_fd = cfd;
			return 0;
		}
		XAL_DEBUG("FAILED: open(%s); errno(%d)", clone_path, errno);
		return -errno;
	}

	if (ioctl(cfd, FICLONE, origin_fd) < 0) {
		err = -errno;
		XAL_DEBUG("FAILED: FICLONE(); errno(%d)%s", errno,
			  errno == EOPNOTSUPP ? " (filesystem lacks reflink)" : "");
		goto fail_created;
	}

	// Harden the clone: immutable makes the kernel refuse defrag (swapext/exchange-range) on
	// it, so its physical extents cannot be relocated for the life of the snapshot. Immutable
	// also blocks unlink/rm even as root, so xal clears it before unlinking
	// (reflink_dir_purge); manual cleanup of an orphaned shadow dir needs: chattr -R -i
	// <mnt>/.xal_snapshot.* && rm -rf <same>.
	err = reflink_chattr_immutable(cfd, true);
	if (err) {
		XAL_DEBUG("FAILED: set immutable on clone(%s); err(%d)%s", clone_path, err,
			  err == -EPERM ? " (need CAP_LINUX_IMMUTABLE)" : "");
		goto fail_created;
	}

	XAL_DEBUG("INFO: reflinked file(%s)", path);
	*clone_fd = cfd;

	return 0;

fail_created:
	close(cfd);
	unlink(clone_path); // we created it with O_EXCL, so it is ours to remove
	return err;
}

static int
process_ino_fiemap(struct xal *xal, char *path, struct xal_inode *self);

static int
xal_be_fiemap_index(struct xal *xal);

void
xal_be_fiemap_close(struct xal *xal)
{
	struct xal_be_fiemap *be;
	kh_path_to_inode_t *inode_map;

	if (!xal) {
		return;
	}

	be = (struct xal_be_fiemap *)&xal->be;

	if (xal->procrole == XAL_PROCROLE_SECONDARY) {
		XAL_DEBUG("INFO: secondary; watcher and snapshot belong to the primary");
	} else {
		// The watch thread is joined first: purging the clones unlinks paths the mountpoint
		// watch reports on.
		if (be->inotify) {
			xal_be_fiemap_inotify_close(be->inotify);
			free(be->inotify);
			be->inotify = NULL;
		}
		if (be->lease) {
			xal_be_fiemap_lease_close(xal);
		}
		// A callback can have re-indexed since xal_close() marked the index dirty; a
		// secondary attaching now must not get a handle on clones about to be purged.
		if (xal->state) {
			xal_mark_dirty(xal);
		}
		if (be->reflink) {
			if (be->reflink->dir_created) {
				reflink_dir_purge(be->reflink->dir);
			}
			free(be->reflink->dir);
			free(be->reflink);
			be->reflink = NULL;
		}
	}

	free(be->mountpoint);
	free(be->subtree);

	inode_map = be->path_inode_map;

	path_map_destroy(inode_map);
	be->path_inode_map = NULL;

	return;
}

static bool
_is_directory_member(char *name)
{
	bool is_self = strcmp(name, ".") == 0;
	bool is_parent = strcmp(name, "..") == 0;
	return !is_self && !is_parent;
}

/*
 * Symlinks, special files and mount points, as far as readdir() and one statx() for a directory
 * tell. Filtering them here saves their slots; process_ino_fiemap() still skips an entry that
 * changes after readdir().
 */
static bool
_is_skipped(DIR *d, struct dirent *entry)
{
	struct statx stx;

	if (entry->d_type == DT_REG) {
		return false;
	}
	if (entry->d_type != DT_DIR && entry->d_type != DT_UNKNOWN) {
		return true;
	}
	/* An entry statx() cannot read is kept, so process_ino_fiemap() reports why. */
	if (statx(dirfd(d), entry->d_name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_TYPE,
		  &stx)) {
		return false;
	}

	return (stx.stx_attributes & STATX_ATTR_MOUNT_ROOT) ||
	       (!S_ISDIR(stx.stx_mode) && !S_ISREG(stx.stx_mode));
}

/* A trailing slash makes lstat() follow a symlink, and doubles the slash in paths built on it. */
static void
_strip_trailing_slashes(char *path)
{
	size_t len = strlen(path);

	while (len > 1 && path[len - 1] == '/') {
		path[--len] = '\0';
	}
}

/* A mountpoint or subtree must be a directory, not a symlink to one. */
static int
_check_root(const char *path, struct stat *sb)
{
	if (lstat(path, sb)) {
		XAL_DEBUG("FAILED: lstat(%s); errno(%d)", path, errno);
		return -errno;
	}
	if (!S_ISDIR(sb->st_mode)) {
		XAL_DEBUG("FAILED: %s is not a directory", path);
		return -ENOTDIR;
	}

	return 0;
}

/* A subtree must also be on the mountpoint's filesystem, whatever its path resolves through. */
static int
_check_subtree(const char *subtree, const struct stat *mnt)
{
	struct stat st;
	int err;

	err = _check_root(subtree, &st);
	if (err) {
		return err;
	}
	if (st.st_dev != mnt->st_dev) {
		XAL_DEBUG("FAILED: subtree(%s) is not on the mountpoint's filesystem", subtree);
		return -EXDEV;
	}

	return 0;
}

static int
retrieve_total_entries(char *path)
{
	struct stat sb;
	struct dirent *entry;
	DIR *d;
	int count, err;

	err = stat(path, &sb);
	if (err) {
		if (errno == ENOENT) {
			XAL_DEBUG("FAILED: stat(%s); No such file or directory, try again", path);
			return -EAGAIN;
		}
		XAL_DEBUG("FAILED: stat(%s); errno(%d)", path, errno);
		return -errno;
	}

	if (!S_ISDIR(sb.st_mode)) {
		XAL_DEBUG("INFO: path(%s) is not a directory", path);
		return 0;
	}

	d = opendir(path);
	if (!d) {
		XAL_DEBUG("FAILED: opendir(); errno(%d)", errno);
		return -errno;
	}

	count = 0;
	entry = readdir(d);
	while (entry) {
		if (!_is_directory_member(entry->d_name)) {
			entry = readdir(d);
			continue;
		}

		if (_is_skipped(d, entry)) {
			entry = readdir(d);
			continue;
		}

		count += 1;
		if (entry->d_type == DT_DIR) {
			char subpath[strlen(path) + 1 + strlen(entry->d_name) + 1];
			int children;

			snprintf(subpath, sizeof(subpath), "%s/%s", path, entry->d_name);
			children = retrieve_total_entries(subpath);

			if (children < 0) {
				closedir(d);
				return children;
			}

			count += children;
		}
		entry = readdir(d);
	}
	closedir(d);

	return count;
}

int
xal_be_fiemap_open(struct xal **xal, char *mountpoint, struct xal_opts *opts)
{
	struct xal *cand;
	struct xfs_fsop_geom geom = {0};
	struct stat sb, root;
	struct statfs fs;
	struct xal_be_fiemap *be;
	char shm_name[XAL_PATH_MAXLEN + 9];
	const char *shm;
	int nallocated, err, fd;

	if (!mountpoint) {
		XAL_DEBUG("FAILED: No mountpoint given");
		return -EINVAL;
	}

	// Accept only known modes: anything unrecognised must not fall through to the watch setup
	// below and be treated as "some mode".
	if ((opts->watch_mode != XAL_WATCHMODE_NONE) &&
	    (opts->watch_mode != XAL_WATCHMODE_REFLINK_SNAPSHOT) &&
	    (opts->watch_mode != XAL_WATCHMODE_READ_LEASE)) {
		XAL_DEBUG("FAILED: watch_mode(%d) is not a valid xal_watchmode", opts->watch_mode);
		return -EINVAL;
	}

	cand = calloc(1, sizeof(*cand));
	if (!cand) {
		XAL_DEBUG("FAILED: calloc(); errno(%d)", errno);
		return -errno;
	}

	cand->root_idx = XAL_POOL_IDX_NONE;
	cand->index_state = &cand->_index_state_storage;
	cand->seq_lock = &cand->_seq_lock_storage;

	be = (struct xal_be_fiemap *)&cand->be;

	be->base.type = XAL_BACKEND_FIEMAP;
	be->base.close = xal_be_fiemap_close;
	be->base.index = xal_be_fiemap_index;

	be->mountpoint = calloc(strlen(mountpoint) + 1, sizeof(char));
	if (!be->mountpoint) {
		XAL_DEBUG("FAILED: calloc(); errno(%d)", errno);
		err = -errno;
		goto failed;
	}

	strcpy(be->mountpoint, mountpoint);
	_strip_trailing_slashes(be->mountpoint);
	err = _check_root(be->mountpoint, &sb);
	if (err) {
		goto failed;
	}
	/* Compared by inode, so no spelling of the root directory gets through. */
	if (!stat("/", &root) && root.st_dev == sb.st_dev && root.st_ino == sb.st_ino) {
		XAL_DEBUG("FAILED: mountpoint(%s) is the root directory, which is not supported",
			  be->mountpoint);
		err = -EINVAL;
		goto failed;
	}

	// Optional subtree: scope the index walk to a path at/under the mountpoint. General to the
	// FIEMAP backend (any watch mode); in reflink-snapshot mode it also bounds what gets
	// cloned, since only the walked files are reflinked.
	if (opts->subtree && strlen(opts->subtree)) {
		be->subtree = strdup(opts->subtree);
		if (!be->subtree) {
			XAL_DEBUG("FAILED: strdup(); errno(%d)", errno);
			err = -errno;
			goto failed;
		}
		_strip_trailing_slashes(be->subtree);

		// Matched against absolute, mountpoint-rooted paths, so it must be an absolute path
		// at or under the mountpoint. Reject a malformed one (relative, typo, wrong mount)
		// rather than silently indexing nothing.
		if (!path_under_basepath(be->subtree, be->mountpoint)) {
			XAL_DEBUG("FAILED: subtree(%s) is not under mountpoint(%s)", be->subtree,
				  be->mountpoint);
			err = -EINVAL;
			goto failed;
		}

		// Require the subtree to exist and be a directory now, so a typo'd or missing path
		// is rejected here with a clear error instead of surfacing later during the walk.
		err = _check_subtree(be->subtree, &sb);
		if (err) {
			goto failed;
		}
	}

	if (opts->watch_mode == XAL_WATCHMODE_READ_LEASE) {
		// read-lease mode: no inotify watch; files are mapped on demand under a lease.
		// Leases and reader counts are this process's; other processes have nothing to pin.
		if (opts->shm_name) {
			XAL_DEBUG("FAILED: XAL_WATCHMODE_READ_LEASE does not support shm_name");
			err = -ENOTSUP;
			goto failed;
		}

		err = xal_be_fiemap_lease_init(cand, be->mountpoint, opts);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_lease_init(); err(%d)", err);
			goto failed;
		}
	} else if (opts->watch_mode == XAL_WATCHMODE_REFLINK_SNAPSHOT) {
		// The clones pin the blocks; the watch below only reports that the filesystem has
		// moved on since.
		size_t dlen;

		be->reflink = calloc(1, sizeof(struct xal_reflink));
		if (!be->reflink) {
			XAL_DEBUG("FAILED: calloc(); errno(%d)", errno);
			err = -errno;
			goto failed;
		}

		dlen = strlen(be->mountpoint) + 32;
		be->reflink->dir = malloc(dlen);
		if (!be->reflink->dir) {
			XAL_DEBUG("FAILED: malloc(); errno(%d)", errno);
			err = -errno;
			goto failed;
		}
		snprintf(be->reflink->dir, dlen, "%s/" XAL_SNAPSHOT_PREFIX "%d", be->mountpoint,
			 (int)getpid());

		// Sweep pre-existing shadow dirs now so orphans are cleaned even if the caller
		// never indexes; xal_index() sweeps again (and resets dir_created) before each
		// (re)snapshot.
		reflink_sweep_orphans(be->mountpoint);

		XAL_DEBUG("INFO: reflink-snapshot mode; clones under dir(%s), subtree(%s)",
			  be->reflink->dir, be->subtree ? be->subtree : "(whole tree)");
	}

	if (opts->watch_mode == XAL_WATCHMODE_REFLINK_SNAPSHOT) {
		be->inotify = calloc(1, sizeof(struct xal_inotify));
		if (!be->inotify) {
			XAL_DEBUG("FAILED: calloc(); errno(%d)", errno);
			err = -errno;
			goto failed;
		}

		err = xal_be_fiemap_inotify_init(be->inotify, opts->watch_mode);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_inotify_init()");
			/* Released what it set up; close must not touch a mutex it never had. */
			free(be->inotify);
			be->inotify = NULL;
			goto failed;
		}
	}

	// Scope the pre-count to the subtree when set: the index walks only that subtree
	// (see xal_be_fiemap_index), so counting from the mountpoint would over-reserve the inode
	// pool.
	// Not counted in read-lease mode: its handle may never be indexed, see
	// xal_extents_attach_fd(), and its pools grow as they are claimed from.
	if (opts->watch_mode == XAL_WATCHMODE_READ_LEASE) {
		nallocated = XAL_LEASE_POOL_GROWBY;
	} else {
		nallocated = retrieve_total_entries(be->subtree ? be->subtree : be->mountpoint);
	}
	if (nallocated < 0) {
		XAL_DEBUG("Failed: retrieve_total_entries()");
		err = nallocated;
		goto failed;
	}

	// Not st_blksize: that is the preferred I/O size, which XFS reports as at least a page, or
	// the stripe width with largeio, while FIEMAP's extents are aligned to the block size.
	if (statfs(be->mountpoint, &fs)) {
		XAL_DEBUG("FAILED: statfs(%s); errno(%d)", be->mountpoint, errno);
		err = -errno;
		goto failed;
	}

	cand->sb.blocksize = fs.f_bsize;
	cand->sb.rootino = sb.st_ino;

	// XFS tells the unique id with its geometry; on another file system it stays zeroed
	fd = open(be->mountpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) {
		if (!ioctl(fd, XFS_IOC_FSGEOMETRY, &geom)) {
			memcpy(cand->sb.uuid, geom.uuid, sizeof(cand->sb.uuid));
		}
		close(fd);
	}

	if (opts->shm_name) {
		if (strlen(opts->shm_name) > XAL_PATH_MAXLEN) {
			XAL_DEBUG("FAILED: shm_name too long");
			err = -EINVAL;
			goto failed;
		}

		cand->procrole = XAL_PROCROLE_PRIMARY;
	}

	shm = NULL;

	if (opts->shm_name) {
		snprintf(shm_name, sizeof(shm_name), "%s_inodes", opts->shm_name);
		shm = shm_name;
	}
	err = xal_pool_map(&cand->inodes, 40000000UL, nallocated, sizeof(struct xal_inode), shm);
	if (err) {
		XAL_DEBUG("FAILED: xal_pool_map(inodes); err(%d)", err);
		goto failed;
	}

	shm = NULL;
	if (opts->shm_name) {
		snprintf(shm_name, sizeof(shm_name), "%s_extents", opts->shm_name);
		shm = shm_name;
	}
	err = xal_pool_map(&cand->extents, 40000000UL, nallocated, sizeof(struct xal_extent), shm);
	if (err) {
		XAL_DEBUG("FAILED: xal_pool_map(extents); err(%d)", err);
		goto failed;
	}

	if (opts->file_lookupmode == XAL_FILE_LOOKUPMODE_HASHMAP) {
		be->path_inode_map = kh_init(path_to_inode);
		if (!be->path_inode_map) {
			XAL_DEBUG("FAILED: kh_init()");
			err = -EINVAL;
			goto failed;
		}
	}

	*xal = cand; // All is good; promote the candidate

	return 0;

failed:
	xal_close(cand);

	return err;
}

static int
compare_dirent(const void *a, const void *b)
{
	const char *da = *(const char **)a;
	const char *db = *(const char **)b;
	return strcmp(da, db);
}

static int
xal_be_fiemap_process_inode_dir(struct xal *xal, char *path, struct xal_inode *inode)
{
	struct xal_be_fiemap *be = (struct xal_be_fiemap *)&xal->be;
	struct dirent *entry;
	char **entries = NULL;
	DIR *d;
	size_t n_entries = 0, capacity = 0;
	int err;

	if (!xal_inode_is_dir(inode)) {
		XAL_DEBUG("FAILED: cannot process directory at path(%s) - not a directory", path);
		return -EINVAL;
	}

	if (be->inotify) {
		err = xal_be_fiemap_inotify_add_watcher(be->inotify, path, inode);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_inotify_add_watcher(); err(%d)", err);
			return err;
		}
	}

	/* Count number of directory entried, no processing yet */
	d = opendir(path);
	if (!d) {
		XAL_DEBUG("FAILED: opendir(); errno(%d)", errno);
		return -errno;
	}

	entry = readdir(d);
	while (entry) {
		char *name;

		if (!_is_directory_member(entry->d_name)) {
			entry = readdir(d);
			continue;
		}

		if (_is_skipped(d, entry)) {
			entry = readdir(d);
			continue;
		}

		// Never index our own reflink shadow dirs (defensive: they are purged before the
		// walk, but skip any that are present so a re-index does not descend in and clone
		// the clones).
		if (be->reflink && strncmp(entry->d_name, XAL_SNAPSHOT_PREFIX,
					   sizeof(XAL_SNAPSHOT_PREFIX) - 1) == 0) {
			entry = readdir(d);
			continue;
		}

		if (n_entries == capacity) {
			char **tmp;

			capacity = capacity ? capacity * 2 : 64;

			tmp = realloc(entries, capacity * sizeof(*entries));
			if (!tmp) {
				XAL_DEBUG("FAILED: realloc(); errno(%d)", errno);
				err = -ENOMEM;
				goto exit;
			}
			entries = tmp;
		}

		name = strdup(entry->d_name);
		if (!name) {
			XAL_DEBUG("FAILED: strdup(); errno(%d)", errno);
			err = -ENOMEM;
			goto exit;
		}

		entries[n_entries++] = name;
		entry = readdir(d);
	}

	qsort(entries, n_entries, sizeof(*entries), compare_dirent);

	err = xal_pool_claim_inodes(&xal->inodes, n_entries, &inode->content.dentries.inodes_idx);
	if (err) {
		XAL_DEBUG("FAILED: xal_pool_claim_inodes(); err(%d)", err);
		goto exit;
	}
	inode->content.dentries.count = 0;

	/* Actually process directory entries */
	for (size_t i = 0; i < n_entries; i++) {
		char *entry_name = entries[i];

		struct xal_inode *dentry = xal_inode_at(xal, inode->content.dentries.inodes_idx +
								 inode->content.dentries.count);

		size_t entry_namelen = strlen(entry_name);

		char dentry_path[strlen(path) + 1 + entry_namelen + 1];

		snprintf(dentry_path, sizeof(dentry_path), "%s/%s", path, entry_name);

		/* Only the leaf name is stored; the path is assembled on demand from the
		 * parent chain, see xal_inode_path(). */
		if (entry_namelen > XAL_INODE_NAME_MAXLEN) {
			XAL_DEBUG("FAILED: name(%s) is %zu bytes, at most %d fit", entry_name,
				  entry_namelen, XAL_INODE_NAME_MAXLEN);
			err = -ENAMETOOLONG;
			goto exit;
		}

		memcpy(dentry->name, entry_name, entry_namelen + 1);
		dentry->namelen = entry_namelen;
		dentry->parent_idx = xal_inode_idx(xal, inode);

		err = process_ino_fiemap(xal, dentry_path, dentry);
		if (err) {
			XAL_DEBUG("FAILED: process_ino_fiemap(); with path(%s)", dentry_path);
			goto exit;
		}
		if (!dentry->ftype) {
			memset(dentry, 0, sizeof(*dentry));
			continue;
		}

		inode->content.dentries.count += 1;
	}

	if (be->path_inode_map) {
		err = path_map_insert(be->path_inode_map, path, inode);
		if (err) {
			XAL_DEBUG("FAILED: path_map_insert(%s); err(%d)", path, err);
			goto exit;
		}
	}

exit:
	closedir(d);

	for (size_t i = 0; i < n_entries; i++) {
		free(entries[i]);
	}
	free(entries);

	return err;
}

/**
 * Run FS_IOC_FIEMAP, with FIEMAP_FLAG_SYNC when 'sync' is set
 *
 * When a writeback of the file failed, then or earlier, the flush still writes the file back but
 * then fails the ioctl with that error, which the kernel reports once, to the first caller that
 * flushes. It says nothing about the mapping, so on any error the ioctl is run again without the
 * flag, and an error that is not the flush's fails that run too; see xal_index() for what the
 * extents then mean.
 */
int
fiemap_ioctl(int fd, struct fiemap *fiemap, bool sync)
{
	fiemap->fm_flags = sync ? FIEMAP_FLAG_SYNC : 0;
	if (!ioctl(fd, FS_IOC_FIEMAP, fiemap)) {
		return 0;
	}

	if (sync) {
		XAL_DEBUG(
		    "INFO: fiemap ioctl() with the flush failed; errno(%d); mapping without it",
		    errno);
		fiemap->fm_flags = 0;
		if (!ioctl(fd, FS_IOC_FIEMAP, fiemap)) {
			return 0;
		}
	}

	XAL_DEBUG("FAILED: fiemap ioctl(); errno(%d)", errno);
	return -errno;
}

/*
 * Two ioctls: the first, with fm_extent_count 0, reports how many extents the file has; the
 * fiemap is then reallocated to fit and the ioctl re-run to read them. A file with no extents
 * stops after the first, as the second would only count again. A mapping that grew in between
 * fills the array without reaching FIEMAP_EXTENT_LAST, and is read again.
 *
 * The first ioctl runs with FIEMAP_FLAG_SYNC, which writes dirty data back first, so delayed
 * allocations are mapped to the blocks they got rather than to no block at all; see
 * fiemap_ioctl() for a file whose writeback failed. The later ones run without it: what they
 * would write back was written during the mapping, which the extents need not describe (see
 * xal_index()), and a flush between a count and its read is when a file being written gains
 * extents.
 */
static int
read_fiemap(int fd, struct fiemap **fiemap_ptr)
{
	struct fiemap *fiemap = *fiemap_ptr;
	size_t extents_size;
	uint32_t n;
	int err;

	if (!fiemap) {
		return -EINVAL;
	}

	for (int attempt = 0; attempt < XAL_FIEMAP_ATTEMPTS; attempt++) {
		fiemap->fm_length = ~0;	     // maximum number of bits
		fiemap->fm_extent_count = 0; // read 0 extents

		err = fiemap_ioctl(fd, fiemap, !attempt);
		if (err) {
			return err;
		}
		if (!fiemap->fm_mapped_extents) {
			return 0;
		}

		extents_size = sizeof(struct fiemap_extent) * fiemap->fm_mapped_extents;

		fiemap = realloc(fiemap, sizeof(struct fiemap) + extents_size);
		if (!fiemap) {
			XAL_DEBUG("FAILED: fiemap realloc(); errno(%d)", errno);
			return -errno;
		}
		// A moved buffer has freed the old one, and the caller frees *fiemap_ptr on every
		// path, so hand the new one back before anything else can fail.
		*fiemap_ptr = fiemap;

		memset(fiemap->fm_extents, 0, extents_size);
		fiemap->fm_extent_count = fiemap->fm_mapped_extents;
		fiemap->fm_mapped_extents = 0;

		err = fiemap_ioctl(fd, fiemap, false);
		if (err) {
			return err;
		}

		n = fiemap->fm_mapped_extents;
		if (n < fiemap->fm_extent_count ||
		    (fiemap->fm_extents[n - 1].fe_flags & FIEMAP_EXTENT_LAST)) {
			return 0;
		}
		XAL_DEBUG("INFO: mapping grew past %" PRIu32 " extents; reading it again", n);
	}

	XAL_DEBUG("FAILED: mapping still growing after %d attempts", XAL_FIEMAP_ATTEMPTS);
	return -EAGAIN;
}

/**
 * Translate the flags of a FIEMAP extent to the bits of enum xal_extent_flag
 */
static uint8_t
fiemap_extent_flag(uint32_t fe_flags)
{
	const uint32_t noaddr = FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC |
				FIEMAP_EXTENT_ENCODED | FIEMAP_EXTENT_DATA_ENCRYPTED |
				FIEMAP_EXTENT_NOT_ALIGNED | FIEMAP_EXTENT_DATA_INLINE |
				FIEMAP_EXTENT_DATA_TAIL;
	uint8_t flag = 0;

	if (fe_flags & FIEMAP_EXTENT_UNWRITTEN) {
		flag |= XAL_EXTENT_UNWRITTEN;
	}
	if (fe_flags & FIEMAP_EXTENT_SHARED) {
		flag |= XAL_EXTENT_SHARED;
	}
	if (fe_flags & noaddr) {
		flag |= XAL_EXTENT_NOADDR;
	}

	return flag;
}

/**
 * Fill an xal extent from a FIEMAP extent, in units of blocksize
 */
void
fiemap_extent_to_xal(const struct fiemap_extent *fe, uint32_t blocksize, struct xal_extent *extent)
{
	extent->start_offset = fe->fe_logical / blocksize;
	extent->start_block = fe->fe_physical / blocksize;
	extent->nblocks = fe->fe_length / blocksize;
	extent->flag = fiemap_extent_flag(fe->fe_flags);
}

static int
xal_be_fiemap_process_inode_file(struct xal *xal, char *path, struct xal_inode *inode)
{
	struct xal_be_fiemap *be = (struct xal_be_fiemap *)&xal->be;
	struct fiemap *fiemap = NULL;
	int fd, map_fd, clone_fd = -1, err = 0;
	struct stat st;

	if (!xal_inode_is_file(inode)) {
		XAL_DEBUG("FAILED: cannot process file at path(%s) - not a file", path);
		return -EINVAL;
	}

	/* Mapped on demand by xal_extents_acquire(), under a lease. */
	if (be->lease) {
		inode->content.extents.count = 0;
		return be->path_inode_map ? path_map_insert(be->path_inode_map, path, inode) : 0;
	}

	/* An entry replaced since it was classified is neither followed nor blocked on. */
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		XAL_DEBUG("FAILED: open(%s); errno(%d)", path, errno);
		return errno == ELOOP ? -EAGAIN : -errno;
	}
	if (fstat(fd, &st)) {
		XAL_DEBUG("FAILED: fstat(%s); errno(%d)", path, errno);
		err = -errno;
		goto failed;
	}
	if (!S_ISREG(st.st_mode)) {
		XAL_DEBUG("FAILED: %s is no longer a regular file, try again", path);
		err = -EAGAIN;
		goto failed;
	}

	// In reflink-snapshot mode, capture extents from a reflink clone (whose blocks stay pinned
	// until the next xal_index() or xal_close()) instead of the live origin, so they stay valid
	// under concurrent writes.
	map_fd = fd;
	if (be->reflink) {
		err = reflink_clone_file(be, path, fd, &clone_fd);
		if (err) {
			XAL_DEBUG("FAILED: reflink_clone_file(path=%s); err(%d)", path, err);
			goto failed;
		}
		map_fd = clone_fd;
	}

	fiemap = malloc(sizeof(struct fiemap));
	if (!fiemap) {
		XAL_DEBUG("FAILED: malloc(); errno(%d)", errno);
		err = -ENOMEM;
		goto failed;
	}
	memset(fiemap, 0, sizeof(struct fiemap));

	err = read_fiemap(map_fd, &fiemap);
	if (err) {
		XAL_DEBUG("FAILED: read_fiemap(); err(%d)", err);
		goto failed;
	}

	if (fiemap->fm_mapped_extents > 0) {
		struct xal_extents *extents;

		err = xal_pool_claim_extents(&xal->extents, fiemap->fm_mapped_extents,
					     &inode->content.extents.extent_idx);
		if (err) {
			XAL_DEBUG("FAILED: xal_pool_claim_extents(); err(%d)", err);
			goto failed;
		}

		extents = &inode->content.extents;
		extents->count = fiemap->fm_mapped_extents;

		for (uint32_t i = 0; i < extents->count; i++) {
			fiemap_extent_to_xal(&fiemap->fm_extents[i], xal->sb.blocksize,
					     xal_extent_at(xal, extents->extent_idx + i));
		}
	}

	free(fiemap);
	if (clone_fd >= 0) {
		close(clone_fd); // clone stays on-disk in the shadow dir; blocks remain pinned
	}
	close(fd);

	if (be->path_inode_map) {
		err = path_map_insert(be->path_inode_map, path, inode);
		if (err) {
			XAL_DEBUG("FAILED: path_map_insert(%s); err(%d)", path, err);
			return err;
		}
	}

	return 0;

failed:
	free(fiemap);
	if (clone_fd >= 0) {
		close(clone_fd);
	}
	if (fd >= 0) {
		close(fd);
	}

	return err;
}

static int
process_ino_fiemap(struct xal *xal, char *path, struct xal_inode *self)
{
	struct statx stx;
	int err;

	if (!path) {
		return -EINVAL;
	}

	err = statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT,
		    STATX_TYPE | STATX_INO | STATX_SIZE, &stx);
	if (err) {
		if (errno == ENOENT) {
			XAL_DEBUG("FAILED: stat(%s); No such file or directory, try again", path);
			return -EAGAIN;
		}
		XAL_DEBUG("FAILED: stat(%s); errno(%d)", path, errno);
		return -errno;
	}

	if (!self->ftype) {
		/* Symlinks, special files and mount points are not indexed; ftype stays 0. */
		if (stx.stx_attributes & STATX_ATTR_MOUNT_ROOT) {
			XAL_DEBUG("INFO: mount point, skipping");
			return 0;
		}
		if (S_ISDIR(stx.stx_mode)) {
			self->ftype = XAL_ODF_DIR3_FT_DIR;
		} else if (S_ISREG(stx.stx_mode)) {
			self->ftype = XAL_ODF_DIR3_FT_REG_FILE;
		} else {
			XAL_DEBUG("INFO: unsupported ftype, skipping");
			return 0;
		}
	}

	self->ino = stx.stx_ino;
	self->size = stx.stx_size;

	switch (self->ftype) {
	case XAL_ODF_DIR3_FT_DIR:
		err = xal_be_fiemap_process_inode_dir(xal, path, self);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_process_inode_dir(); err(%d)", err);
			return err;
		}
		break;
	case XAL_ODF_DIR3_FT_REG_FILE:
		err = xal_be_fiemap_process_inode_file(xal, path, self);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_process_inode_file(); err(%d)", err);
			return err;
		}
		break;
	default:
		XAL_DEBUG("FAILED: unsupported ftype");
		return -ENOSYS;
	}

	return 0;
}

int
xal_be_fiemap_index(struct xal *xal)
{
	struct xal_be_fiemap *be = (struct xal_be_fiemap *)&xal->be;
	struct xal_inode *root;
	struct stat sb;
	int err;

	if (!strlen(be->mountpoint)) {
		XAL_DEBUG("FAILED: xal object has no mountpoint");
		return -EINVAL;
	}

	// Leases point at inodes in the pools about to be cleared. Refused before the index state
	// changes, so that a caller holding extents keeps a usable handle.
	err = xal_be_fiemap_lease_reset(xal, false);
	if (err) {
		XAL_DEBUG("FAILED: xal_be_fiemap_lease_reset(); err(%d)", err);
		return err;
	}

	if (be->inotify) {
		pthread_mutex_lock(&be->inotify->index_lock);
	}

	atomic_store(xal->index_state, XAL_STATE_INDEXING);

	XAL_DEBUG("INFO: waiting for xal lock");
	atomic_fetch_add(xal->seq_lock, 1);

	err = _check_root(be->mountpoint, &sb);
	if (err) {
		goto exit;
	}
	if (be->subtree) {
		err = _check_subtree(be->subtree, &sb);
		if (err) {
			goto exit;
		}
	}

	xal_pool_clear(&xal->inodes);
	xal_pool_clear(&xal->extents);

	// The map points into the pools just cleared; the walk repopulates it, but it
	// frees the keys a concurrent kh_get() may be comparing against; see xal_get_inode()
	path_map_clear(be->path_inode_map);

	if (be->inotify) {
		/* Clear before draining: inotify_rm_watch() queues an IN_IGNORED per watch. */
		err = xal_be_fiemap_inotify_clear_inode_map(be->inotify);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_inotify_clear_inode_map(); err(%d)", err);
			goto exit;
		}

		err = xal_be_fiemap_inotify_drain(be->inotify);
		if (err) {
			XAL_DEBUG("FAILED: xal_be_fiemap_inotify_drain(); err(%d)", err);
			goto exit;
		}
	}

	err = xal_pool_claim_inodes(&xal->inodes, 1, &xal->root_idx);
	if (err) {
		XAL_DEBUG("FAILED: xal_pool_claim_inodes(); err(%d)", err);
		goto exit;
	}

	root = xal_inode_at(xal, xal->root_idx);
	root->ino = xal->sb.rootino;
	root->ftype = XAL_ODF_DIR3_FT_DIR;
	root->namelen = 0;
	root->name[0] = '\0';
	root->parent_idx = XAL_POOL_IDX_NONE;
	root->content.extents.count = 0;
	root->content.dentries.count = 0;

	// In reflink mode, sweep every shadow dir under the mountpoint before the walk -- orphans
	// left by a crashed prior run (any pid) and this handle's own previous index -- then reset
	// so the dir is rebuilt fresh. This cleans orphans, makes a re-index re-snapshot the
	// current tree, and keeps the shadow dir absent while the mountpoint is enumerated (so the
	// walk cannot descend into it and clone the clones).
	if (be->reflink) {
		reflink_sweep_orphans(be->mountpoint);
		be->reflink->dir_created = false;
	}

	// Scope the walk to the subtree when set: only files under it are indexed, so there is no
	// reason to traverse anything outside it. Rerooting the tree at the subtree keeps
	// absolute-path lookups working -- xal_be_fiemap_get_inode() strips the same subtree prefix
	// as its basepath (see there).
	char *walk_root = be->subtree ? be->subtree : be->mountpoint;

	err = process_ino_fiemap(xal, walk_root, root);
	if (err) {
		XAL_DEBUG("FAILED: process_ino_fiemap(); err(%d)", err);
		goto exit;
	}

	if (be->reflink) {
		XAL_DEBUG("INFO: reflink snapshot complete; clones under dir(%s)",
			  be->reflink->dir);
	}

	err = xal_be_fiemap_lease_prepare(xal);
	if (err) {
		XAL_DEBUG("FAILED: xal_be_fiemap_lease_prepare(); err(%d)", err);
		goto exit;
	}

exit:
	atomic_fetch_add(xal->seq_lock, 1);
	be->path_inode_map_seq = xal_get_seq_lock(xal);
	xal_mark_index_done(xal, err);

	if (be->inotify) {
		pthread_mutex_unlock(&be->inotify->index_lock);
	}

	return err;
}

static int
build_hashmap_walk(struct xal *xal, struct xal_inode *inode, char *path, size_t path_nbytes)
{
	struct xal_be_fiemap *be = (struct xal_be_fiemap *)&xal->be;
	int err;

	err = xal_inode_path(xal, inode, path, path_nbytes);
	if (err < 0) {
		XAL_DEBUG("FAILED: xal_inode_path(%s); err(%d)", inode->name, err);
		return err;
	}

	err = path_map_insert(be->path_inode_map, path, inode);
	if (err) {
		XAL_DEBUG("FAILED: path_map_insert(%s); err(%d)", path, err);
		return err;
	}

	if (xal_inode_is_dir(inode)) {
		for (uint32_t i = 0; i < inode->content.dentries.count; i++) {
			struct xal_inode *child =
			    xal_inode_at(xal, inode->content.dentries.inodes_idx + i);

			if (!child) {
				XAL_DEBUG("FAILED: dentry index out of range");
				return -ESTALE;
			}

			/* One buffer for the whole walk; the key is copied before recursing */
			err = build_hashmap_walk(xal, child, path, path_nbytes);
			if (err) {
				return err;
			}
		}
	}

	return 0;
}

int
xal_build_lookup_hashmap(struct xal *xal)
{
	struct xal_be_fiemap *be;
	char path[XAL_INODE_PATH_MAXLEN + 1];
	struct xal_inode *root;
	int err;

	if (!xal) {
		return -EINVAL;
	}

	be = (struct xal_be_fiemap *)&xal->be;

	if (be->base.type != XAL_BACKEND_FIEMAP) {
		XAL_DEBUG("FAILED: xal not opened with backend FIEMAP");
		return -EINVAL;
	}

	if (xal_is_dirty(xal)) {
		XAL_DEBUG("FAILED: File system has changed");
		return -ESTALE;
	}

	root = xal_inode_at(xal, xal->root_idx);
	if (!root) {
		XAL_DEBUG("FAILED: root index out of range; index rewritten under us");
		return -ESTALE;
	}

	path_map_destroy(be->path_inode_map);
	be->path_inode_map = NULL;

	be->path_inode_map = kh_init(path_to_inode);
	if (!be->path_inode_map) {
		XAL_DEBUG("FAILED: kh_init()");
		return -ENOMEM;
	}

	be->path_inode_map_seq = xal_get_seq_lock(xal);
	err = build_hashmap_walk(xal, root, path, sizeof(path));
	if (err) {
		XAL_DEBUG("FAILED: build_hashmap_walk(); err(%d)", err);
		path_map_destroy(be->path_inode_map);
		be->path_inode_map = NULL;
		return err;
	}

	return 0;
}

int
xal_be_fiemap_get_inode(struct xal *xal, char *path, struct xal_inode **inode)
{
	struct xal_be_fiemap *be;
	struct xal_inode *root;
	char *basepath, *remainder;
	int err;

	if (!xal) {
		XAL_DEBUG("FAILED: no xal given");
		return -EINVAL;
	}

	if (!path) {
		XAL_DEBUG("FAILED: no path given");
		return -EINVAL;
	}

	be = (struct xal_be_fiemap *)&xal->be;

	if (be->base.type != XAL_BACKEND_FIEMAP) {
		XAL_DEBUG("FAILED: xal not opened with backend FIEMAP; be(%d)", be->base.type);
		return -EINVAL;
	}

	root = xal_inode_at(xal, xal->root_idx);
	if (!root) {
		XAL_DEBUG("FAILED: root index out of range; index rewritten under us");
		return -ESTALE;
	}

	// Match the basepath to the indexed tree root: when a subtree is set the walk is rerooted
	// at it, so strip the subtree prefix (not the mountpoint) from the query.
	basepath = be->subtree ? be->subtree : be->mountpoint;

	remainder = path_under_basepath(path, basepath);
	if (!remainder) {
		XAL_DEBUG("FAILED: path(%s) is not under basepath(%s)", path, basepath);
		return -EINVAL;
	}

	if (!remainder[0] || strcmp(remainder, "/") == 0) {
		*inode = root;
		return 0;
	}

	if (be->path_inode_map) {
		kh_path_to_inode_t *map = be->path_inode_map;
		khiter_t iter;

		if (be->path_inode_map_seq != xal_get_seq_lock(xal)) {
			XAL_DEBUG("FAILED: map built from an earlier index");
			return -ESTALE;
		}
		iter = kh_get(path_to_inode, map, path);

		if (iter == kh_end(map)) {
			XAL_DEBUG("FAILED: kh_get(%s)", path);
			return -ENOENT;
		}

		*inode = kh_val(map, iter);

	} else {
		err = search_by_traversal(xal, root, path, basepath, inode);
		if (err) {
			XAL_DEBUG("FAILED: search_by_traversal(%s); err(%d)", path, err);
			return err;
		}
	}

	return 0;
}
