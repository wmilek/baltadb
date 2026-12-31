# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0

"""`diag app list`, `show` and `delete` on the native_sim build.

The store holds the objects of diag_fixtures.py and a few more applications:
one whose delete was interrupted, and one for each reason to refuse a delete.
What a command did is judged from an export of the whole store, not from what
it said: a delete must remove the objects the application owns, and leave
every other one as it was.
"""

import re
import struct
import sys
from pathlib import Path

import pytest
from twister_harness import DeviceAdapter, Shell

sys.path.insert(0, str(Path(__file__).resolve().parent))
import diag_fixtures as fx    # noqa: E402
import diag_store             # noqa: E402
from diag_store import has    # noqa: E402

NEXT_ID = 200


def key(cc: str, instance: int = 0) -> int:
    return fx.fourcc(cc) << 32 | instance


KVDB_CFG = f'KVDB/0x{fx.fnv1a32("cfg"):08x}'
# A key whose FourCC does not print.
RAW_KEY = 0x0102030400000005
# blob_db's debug log, which this build prints as it happens.
DELETED = re.compile(r'blob_db\.delete_impl: delete id=(\d+)')


def entries(rreg: bytes) -> dict[int, int]:
    assert rreg[:4] == b'RREG'
    n = struct.unpack_from('<H', rreg, 6)[0]
    return dict(struct.unpack_from('<QQ', rreg, 8 + 16 * i) for i in range(n))


def objects() -> dict[int, bytes]:
    objs = fx.objects()
    roots = entries(objs[1])
    roots.update({key('HALF'): 110, key('SHAR'): 120, key('OLDK'): 130,
                  key('DUPL'): 140, key('SELF'): 150, RAW_KEY: 160,
                  key('MANY'): 170, key('OWNL'): 57})
    objs.update({
        1: fx.rreg(list(roots.items())),

        # Power was cut while this one was being deleted: its first map is
        # marked and has lost a bucket (113), its second (114) is gone, its
        # third was not reached. Written by zcbor's default encoding.
        110: fx.superblock(2, {1: (111, 0, 1), 2: (114, 0, 1),
                               3: (115, 2, 1)}, enc=fx.cbor_indef),
        111: fx.kvhash_dir(3, 1, [112, 113], magic='KVHD'),
        112: fx.kv_entry(b'a', b'1'),
        115: fx.kvhash_dir(2, 1, [0, 116]),
        116: fx.kv_entry(b'b', b'2'),

        # Each of these owns a map that could go, and one that must not: the
        # kvdb store's, one in a format kvhash no longer reads, the same map
        # twice, its own superblock.
        120: fx.superblock(1, {1: (121, 0, 1), 2: (11, 0, 1)}),
        121: fx.kvhash_dir(3, 1, [0, 0]),
        130: fx.superblock(1, {1: (131, 0, 1), 2: (52, 0, 1)}),
        131: fx.kvhash_dir(3, 1, [0, 0]),
        140: fx.superblock(1, {1: (141, 0, 1), 2: (141, 0, 1)}),
        141: fx.kvhash_dir(3, 1, [0, 0]),
        150: fx.superblock(1, {1: (151, 0, 1), 2: (150, 0, 1)}),
        151: fx.kvhash_dir(3, 1, [0, 0]),

        # An application that has no container yet.
        160: fx.superblock(1, {}),

        # One with many. While it was taken for the one application this tool
        # used to know, which had two tables, no other could be deleted.
        170: fx.superblock(2, {t: (170 + t, 0, 1) for t in range(1, 10)},
                           {3: 5, 4: 1, 5: 9}),
        **{170 + t: fx.kvhash_dir(2, 1, [0, 0]) for t in range(1, 10)},
    })
    return objs


@pytest.fixture(scope='module')
def store(dut: DeviceAdapter, shell: Shell):
    diag_store.load(dut, shell, NEXT_ID, objects())
    return shell


def _same(before: dict[int, bytes], after: dict[int, bytes],
          gone: set[int] = frozenset(), unregistered: int | None = None):
    """@p after is @p before without the objects @p gone and without the
    registry entry @p unregistered, and nothing else is different."""
    assert set(before) - set(after) == set(gone)
    assert set(after) <= set(before)
    roots = entries(before[1])
    if unregistered is not None:
        del roots[unregistered]
    assert entries(after[1]) == roots
    assert {i: b for i, b in after.items() if i != 1} == \
        {i: b for i, b in before.items() if i != 1 and i not in gone}


def test_list(store: Shell):
    lines = store.exec_command('diag app list')
    text = '\n'.join(lines)
    apps, _, others = text.partition('not by the recommended superblock')
    for row in (r"'SENS'/0x00000000 +30 +2 +2\b",
                r"'MANY'/0x00000000 +170 +2 +9\b",
                r"'APPX'/0x00000001 +80 +7 +3\b",
                r"'HALF'/0x00000000 +110 +2 +3\b",
                r'0x0102030400000005 +160 +1 +0\b'):
        assert re.search(row, apps), (row, text)
    for row in (r"'KVDB'/0x[0-9a-f]{8} kvdb +10 +kvdb",
                r"'BFS1'/0x00000000 blobfs +20 +blobfs",
                r"'LOGR'/0x00000001 +40 +logring",
                r"'OWNL'/0x00000000 +57 +cbor",
                r"'XXXX'/0x00000007 +99 +\(unbound\)"):
        assert re.search(row, others), (row, text)
    assert 'incomplete' not in text, text


def test_show(store: Shell):
    # A key can be typed short, or pasted from the listing.
    for name in ('APPX/1', "'APPX'/0x00000001", '0x4150505800000001'):
        text = '\n'.join(store.exec_command(f'diag app show {name}'))
        assert "'APPX'/0x00000001: superblock 80, version 7, 3 containers" \
            in text, text
        assert re.search(r'1 +required +1 +81 +kvhash +v3', text), text
        assert re.search(r'5 +preserve +2 +86 +logring +chain', text), text
        assert re.search(r'9 +derived +1 +90 +kvhash +v3', text), text

    text = '\n'.join(store.exec_command('diag app show SENS'))
    assert re.search(r'1 +required +1 +31 +kvhash +v3.*depth=2', text), text
    assert re.search(r'2 +required +1 +32 +kvhash +v3', text), text

    text = '\n'.join(store.exec_command('diag app show HALF'))
    assert 'destroy committed' in text, text
    assert re.search(r'2 +required +1 +114 +\(unbound\)', text), text


@pytest.mark.parametrize('cmd,why', [
    ('diag app show NONE', 'not in the root registry'),
    ('diag app show SENS/1', 'not in the root registry'),
    ('diag app show SENSX', 'not a number'),
    ('diag app show SEN/1', 'not a registry key'),
    (f'diag app show {KVDB_CFG}', 'not an application'),
    ('diag app show XXXX/7', 'registered but not bound'),
    ('diag app delete NONE yes', 'not in the root registry'),
    ('diag app delete SENS no', 'usage:'),
    # Structures of the libraries, not applications of this kind.
    (f'diag app delete {KVDB_CFG} yes', 'not an application'),
    ('diag app delete BFS1 yes', 'not an application'),
    ('diag app delete LOGR/1 yes', 'not an application'),
    # An application, but its superblock has a layout of its own.
    ('diag app delete OWNL yes', 'not an application'),
    # Applications that own something that cannot, or must not, go.
    ('diag app delete SHAR yes', "container 11 also belongs to 'KVDB'"),
    ('diag app delete OLDK yes', '52 is not a container this build'),
    ('diag app delete DUPL yes', 'tables 1 and 2 both name id 141'),
    ('diag app delete SELF yes', 'table 2 names id 150'),
])
def test_refused(store: Shell, cmd: str, why: str):
    lines = store.exec_command(cmd)
    assert has(lines, why), lines
    assert not has(lines, 'destroyed') and not has(lines, 'deleted \''), lines


def test_refused_and_unconfirmed_write_nothing(store: Shell):
    # Runs after test_refused, on the same store.
    for name in ('APPX/1', 'SENS', 'HALF', 'XXXX/7'):
        lines = store.exec_command(f'diag app delete {name}')
        assert has(lines, f'run `diag app delete {name} yes`'), lines
    assert diag_store.dump(store) == objects()


@pytest.mark.parametrize('name,registered,gone', [
    # The spilled key and value, the evicted log entry: all of it.
    ('APPX/1', key('APPX', 1), {80, 81, 82, 83, 84, 85, 79, 86, 87, 88, 90}),
    # A two-level map.
    ('SENS', key('SENS'), {30, 31, 32, 33, 34, 35}),
    # What an interrupted delete left.
    ('HALF', key('HALF'), {110, 111, 112, 115, 116}),
    # Interrupted one step later: only the entry is left.
    ('XXXX/7', key('XXXX', 7), set()),
    ('0x0102030400000005', RAW_KEY, {160}),
    ('MANY', key('MANY'), set(range(170, 180))),
])
def test_delete(store: Shell, name: str, registered: int, gone: set[int]):
    before = diag_store.dump(store)
    lines = store.exec_command(f'diag app delete {name} yes')
    assert has(lines, 'deleted '), lines
    _same(before, diag_store.dump(store), gone, registered)
    if name == 'APPX/1':
        # The log's root goes after its entries. Power lost in between would
        # otherwise strand them: nothing else names them.
        order = [int(m[1]) for m in map(DELETED.search, lines) if m]
        assert {79, 86, 87, 88} <= set(order), lines
        assert order.index(86) > max(map(order.index, (79, 87, 88))), order

    lines = store.exec_command(f'diag app delete {name} yes')
    assert has(lines, 'not in the root registry'), lines


def test_deleted_after_a_remount(store: Shell):
    before = diag_store.dump(store)
    assert has(store.exec_command('blob_db unmount'), 'unmounted')
    assert has(store.exec_command('diag app list'), 'not mounted')
    assert has(store.exec_command('blob_db mount'), 'mounted, ')
    assert diag_store.dump(store) == before
    lines = store.exec_command('diag app list')
    assert has(lines, "'SHAR'") and has(lines, "'KVDB'"), lines
    assert not has(lines, "'SENS'") and not has(lines, "'APPX'"), lines


def test_no_registry(store: Shell):
    assert has(store.exec_command('blob_db format yes'), 'formatted')
    assert has(store.exec_command('diag app list'), 'no root registry')
