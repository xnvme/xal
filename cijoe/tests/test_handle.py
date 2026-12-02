import logging as log
import re
from pprint import pprint
from pathlib import Path


def sb_uuid(cijoe, args: str = ""):
    """The unique id 'xal --meta' prints, and the one 'xfs_db' reads from the device"""

    dev_path = cijoe.getconf("xal.dev_path", None)

    err, state = cijoe.run(f"xal {args} --meta {dev_path}")
    assert not err
    got = re.search(r"sb\.uuid: (\S+)", state.output())
    assert got

    err, state = cijoe.run(f"xfs_db -r -c uuid {dev_path}")
    assert not err
    want = re.search(r"UUID = (\S+)", state.output())
    assert want

    return got.group(1), want.group(1)


def test_open_close(cijoe):

    log.error(cijoe.config)

    dev_path = cijoe.getconf("xal.dev_path", None)

    err, state = cijoe.run(f"xal {dev_path}")
    assert not err


def test_sb_uuid(cijoe):
    """The XFS backend reads the unique id from the superblock"""

    got, want = sb_uuid(cijoe)
    assert got == want
