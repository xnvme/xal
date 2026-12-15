"""
The XFS backend on a filesystem made with nrext64=1, where the 32-bit extent count field of an
inode holds the attr fork's count. Whether mkfs.xfs enables nrext64 by default depends on its
version and distribution, so the test makes such a filesystem of its own, on a loop device over
/dev/shm.
"""

import re
from pathlib import Path

import pytest
import yaml

SETXATTR = """python3 -c 'import os, sys; os.setxattr(sys.argv[1], "user.x", b"a" * 65536)'"""


def _output(cijoe, cmd) -> str:
    out = Path(cijoe.getconf("xal.artifacts.path")) / "nrext64.out"
    err, _ = cijoe.run(f"{cmd} > {out}")
    assert not err, f"failed: {cmd}"
    return out.read_text()


def test_attr_extents_on_nrext64(cijoe):
    """A file and a directory whose attr forks hold extents: xal lists every data extent of the
    file and every entry of the directory"""

    for tool in ["losetup", "mkfs.xfs", "xfs_io", "xfs_db"]:
        err, _ = cijoe.run(f"command -v {tool}")
        if err:
            pytest.skip(f"{tool} is not installed")
    if _output(cijoe, "findmnt -n -o FSTYPE -T /dev/shm").strip() != "tmpfs":
        pytest.skip("/dev/shm is not tmpfs")

    img = "/dev/shm/xal_nrext64.img"
    mnt = "/dev/shm/xal_nrext64.mnt"
    pad = "a" * 238
    names = [f"long-name-{i:06d}-{pad}" for i in range(200)]
    loop = ""

    err, _ = cijoe.run(f"test -e {img} || test -e {mnt}")
    assert err, f"{img} or {mnt} is left over from an earlier run; remove them first"

    try:
        for cmd in [
            f"truncate -s 512M {img}",
            f"mkfs.xfs -q -b size=4096 -n size=8192 -i nrext64=1 {img}",
        ]:
            err, _ = cijoe.run(cmd)
            assert not err, f"failed: {cmd}"
        loop = _output(cijoe, f"sudo losetup -f --show {img}").strip()
        assert loop.startswith("/dev/loop"), f"losetup gave {loop!r}"

        # Holes give the file 3 data extents, and a 64 KiB value does not fit in the inode; O_DIRECT
        # allocates each file's block before the next directory block, so each is its own extent
        for cmd in [
            f"mkdir {mnt}",
            f"sudo mount {loop} {mnt}",
            f"sudo chown $USER {mnt}",
            f"xfs_io -f -c 'pwrite -q 0 4k' -c 'pwrite -q 8k 4k' -c 'pwrite -q 16k 4k' {mnt}/f",
            f"{SETXATTR} {mnt}/f",
            f"mkdir {mnt}/d",
            (
                f'i=0; while [ "$i" -lt {len(names)} ]; do '
                f'dd if=/dev/urandom of={mnt}/d/long-name-$(printf %06d "$i")-{pad} bs=4K count=1 '
                "oflag=direct status=none || break"
                f'; i=$((i + 1)); done; [ "$i" -eq {len(names)} ]'
            ),
            f"{SETXATTR} {mnt}/d",
            f"sudo umount {mnt}",
        ]:
            err, _ = cijoe.run(cmd)
            assert not err, f"failed: {cmd}"

        # On extents-format NREXT64 inodes with fewer, but some, attr extents than data extents, the
        # 32-bit count field gives a wrong count that also leaves the directory short of entries
        fields = {}
        for name in ["f", "d"]:
            out = _output(
                cijoe,
                f"xfs_db -r -c 'path /{name}' "
                f"-c 'print core.format core.nextents core.naextents v3.nrext64' {img}",
            )
            fields[name] = {k: int(v) for k, v in re.findall(r"(\S+) = (\d+)", out)}
        for v in fields.values():
            assert v["core.format"] == 2 and v["v3.nrext64"] == 1, fields
            assert 0 < v["core.naextents"] < v["core.nextents"], fields

        nextents = fields["f"]["core.nextents"]
        bmap = yaml.safe_load(_output(cijoe, f"sudo xal --backend xfs --bmap {loop}")) or {}
        extents = bmap.get(f"{loop}/f") or []
        found = _output(cijoe, f"sudo xal --backend xfs --find {loop}").splitlines()
        got = sorted(l[len(f"{loop}/d/") :] for l in found if l.startswith(f"{loop}/d/"))
        assert len(extents) == nextents and got == names, (
            f"xal lists {len(extents)} of the {nextents} extents of /f "
            f"and {len(got)} of the {len(names)} entries of /d"
        )
    finally:
        cijoe.run(f"mountpoint -q {mnt} && sudo umount {mnt}")
        if loop.startswith("/dev/loop"):
            cijoe.run(f"sudo losetup -d {loop}")
        cijoe.run(f"rm -f {img}; rmdir {mnt}")
