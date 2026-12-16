# xal-server

Builds an xal index for each configured device and publishes it over POSIX shared memory, so
several processes can query one index without each scanning the filesystem.

There is no socket and no handshake: the shared memory names in the configuration are the entire
interface between the server and its readers.

## Configuration

TOML, passed with `--config`. The install writes a template to
`$prefix/etc/xal/xal-server.conf.example` and nothing else -- `make` re-runs `meson install` on
every build, so writing `xal-server.conf` itself would discard your edits each time. Copy it once:

```bash
sudo cp /usr/local/etc/xal/xal-server.conf.example /usr/local/etc/xal/xal-server.conf
```

The template ships `devices = []`, which is rejected rather than treated as "nothing to do", so it
is a starting point and not a runnable config. The systemd unit and the commands below all name
`xal-server.conf`, so without that copy a fresh install has a unit pointing at a missing file.

```toml
# CRITICAL = 0, WARNING = 1, NOTICE = 2, INFO = 3, DEBUG = 4
log_level = 2

devices = [
  { uri = "/dev/nvme0n1", shm_name = "/xal_dev0" },
  { uri = "/dev/nvme0n2", shm_name = "/xal_dev1", mountpoint = "/mnt/data", subtree = "/mnt/data/videos" },
]

[xal]
# none = 0, reflink snapshot = 1. Nothing else is valid; see enum xal_watchmode.
#
#   none              nothing is watched and nothing is pinned. The published extents are a
#                     snapshot of the filesystem as it was at index time and a foreign write can
#                     invalidate them at any point. For a deployment that owns the filesystem:
#                     a reader that changes it calls xal_mark_dirty() to have it re-indexed.
#   reflink snapshot  every indexed file is cloned into a shadow directory, so the blocks stay
#                     pinned and readers keep valid LBAs under foreign writes. Needs an XFS
#                     mount made with reflink=1, and CAP_LINUX_IMMUTABLE to protect the clones.
watchmode = 0
```

| Key | Required | Meaning |
|-----|----------|---------|
| `log_level` | no | syslog verbosity; defaults to NOTICE |
| `devices[].uri` | yes | block device to index; must be mounted |
| `devices[].shm_name` | yes | name readers pass to `xal_from_shm()` |
| `devices[].mountpoint` | no | looked up in `/proc/mounts` when omitted |
| `devices[].subtree` | no | absolute path at or under the mountpoint to restrict the index to |
| `xal.watchmode` | no | see `enum xal_watchmode`; defaults to none |

`shm_name` is spelled out rather than derived from the position in `devices`, because readers
depend on it: a name that shifted when the list was reordered would silently point a reader at a
different device. Two entries sharing a name is refused.

The server uses the FIEMAP backend, which needs the filesystem mounted. It never opens an xNVMe
device, so `xal_extent_in_lba()` does not work on an index it published -- use
`xal_extent_in_bytes()`.

## Running

```bash
sudo xal-server --config /usr/local/etc/xal/xal-server.conf
```

Or, where the systemd unit was installed (`systemctl cat xal-server` to check -- it is only
installed when systemd's pkg-config was present at configure time):

```bash
sudo systemctl daemon-reload
sudo systemctl start xal-server
journalctl -u xal-server -f
```

A `systemctl stop` issued while a device is still indexing waits for that index to finish, so a
large tree can exceed the unit's default `TimeoutStopSec` and be SIGKILLed -- which skips the
shared memory unlink. Raise it in `xal-server.service.in` if your indexes are long.

The server logs to syslog under the identity `xal-server`, exits on SIGTERM/SIGINT/SIGHUP, and
closes each index on the way out -- which unlinks the shared memory. Readers must be done before
then.

## Reading an index

A reader attaches with `xal_from_shm()` and gets a read-only handle supporting the full query API.
Everything else -- superblock, backend, mountpoint, root inode -- comes out of the shared state
region, so nothing has to be passed alongside the name.

```c
struct xal *xal;
struct xal_extents *extents;
int err;

err = xal_from_shm("/xal_dev0", &xal);
if (err) {
	return err;
}

err = xal_get_extents(xal, "/videos/clip.mp4", &extents);

xal_close(xal); // unmaps; does not unlink, the server owns the regions
```

`xal_open()` with `opts.shm_name` set reaches the same place: finding a published index under the
name, it attaches as a secondary instead of opening the device. `xal_get_procrole()` reports which
of the two happened.

Three errors from an attach mean "not yet", not failure, and a reader starting alongside the server
should retry on them:

| Error | Meaning |
| ----- | ------- |
| `-EAGAIN` | the region exists but the server is still setting it up |
| `-ESTALE` | the region is set up, but the first `xal_index()` has not finished |
| `-ENOENT` | no index is published under that name |

`-EPROTO` is the opposite: the server published a state region this reader cannot read, because the
two were built against different xal versions. Retrying never clears it; rebuild both sides.

## Staying current

With a watch mode other than `none`, the server watches each filesystem and re-indexes when it
changes, rewriting the pools in place under a sequence lock. Attached readers see the update
without reattaching, but a walk that raced the rewrite fails with `-ESTALE`; check
`xal_is_dirty()`, or retry.

A reader that built a lookup map with `xal_build_lookup_hashmap()` is the exception: the map
points into the pools as they were, so after a re-index `xal_get_inode()`, `xal_get_extents()`
and `xal_get_dentries()` fail with `-ESTALE` for any path below the indexed root until the
reader builds the map again. On `-ESTALE`, such a reader waits until `xal_is_dirty()` is false,
builds the map again, and retries; a build that fails with `-ESTALE` is repeated the same way.
The build frees the old map, so no lookup or other build may run on the same handle during it:
one thread rebuilds while the others wait, or each thread uses its own handle.

`XAL_WATCHMODE_REFLINK_SNAPSHOT` also pins the blocks, so that only a re-index by this server can
change what a reader sees. See `enum xal_watchmode` in `libxal.h` for the guarantee in
full.

With `none`, nothing is watched: a reader that changed the filesystem itself, say by an
allocating write, calls `xal_mark_dirty()` on its handle. The server polls for that mark every
10 ms and re-indexes; a failed re-index stays dirty and is retried after a wait that doubles
on each failure, up to a second. A re-index maps every file anew and first writes its dirty data
back, so marks that come faster than a re-index completes keep the index dirty, and readers
retrying on `-ESTALE` wait for them all.

### Reader protocol

A reader works against the shared region by reference and validates the sequence lock around use:

```c
do {
        seq = xal_get_seq_lock(xal);                  /* odd: the pools are mid-rewrite */
        /* resolve extents, issue the reads, wait for completion */
} while ((seq & 1) || seq != xal_get_seq_lock(xal));  /* odd or changed? not trustworthy, retry */
```

Take the second reading **after the I/O has completed**, not after merely issuing it, and note
that the check catches a bad read rather than preventing it. `xal_get_extents()` in `libxal.h`
documents why.

One operational consequence: a read that raced a re-index can deliver another file's bytes into
the reader's buffer. On a mount the reader already has read access to, that is a correctness
problem solved by discarding and retrying -- treat it as an isolation problem only if the reader
is not trusted with the rest of the filesystem.

If re-indexing fails, the server logs it at ERROR and the index stays dirty. With a watch mode
other than `none`, the next change the watch sees triggers another attempt; with `none`, the
backoff above does.
