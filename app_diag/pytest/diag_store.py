# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0

"""Put a known set of objects in the store of a running app_diag, and read
the whole store back, over its shell."""

import sys
from pathlib import Path

from twister_harness import DeviceAdapter, Shell

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
import blob_db_export as bx  # noqa: E402


def has(lines: list[str], text: str) -> bool:
    return any(text in line for line in lines)


def load(dut: DeviceAdapter, shell: Shell, next_id: int,
         objs: dict[int, bytes]) -> None:
    """Format the store and import @p objs, one line at a time."""
    lines = shell.exec_command('blob_db format yes')
    assert has(lines, 'formatted and mounted'), lines
    for line in bx.pack_lines({'next_id': next_id}, objs):
        # Not exec_command: it waits for the echo of the command, which the
        # shell wraps at the terminal width. Wait for the reply instead.
        dut.write(f'blob_db import {line}\n'.encode())
        replies = [r for r in bx.scan(dut.readlines_until(
            regex=r'%BDB1 [AN] ', timeout=5.0))[0] if r.type in ('A', 'N')]
        assert len(replies) == 1 and replies[0].type == 'A', (line, replies)


def dump(shell: Shell) -> dict[int, bytes]:
    """Every live object, by id."""
    records, bad = bx.scan(shell.exec_command('blob_db export'))
    assert bad == 0
    d = bx.Dump()
    d.add(records)
    assert d.problems() == ([], []), d.problems()
    return d.complete()
