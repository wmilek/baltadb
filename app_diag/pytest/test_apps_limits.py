# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0

"""`diag app` in a build too small for the store: it says that it does not see
everything, and deletes nothing, not even an application it does see whole.

Run with CONFIG_APP_DIAG_TABLES_MAX, or CONFIG_APP_DIAG_HINTS_MAX, below what
the store of diag_fixtures.py needs.
"""

import sys
from pathlib import Path

import pytest
from twister_harness import DeviceAdapter, Shell

sys.path.insert(0, str(Path(__file__).resolve().parent))
import diag_fixtures as fx    # noqa: E402
import diag_store             # noqa: E402
from diag_store import has    # noqa: E402


@pytest.fixture(scope='module')
def store(dut: DeviceAdapter, shell: Shell):
    diag_store.load(dut, shell, 100, fx.objects())
    return shell


def test_says_so(store: Shell):
    for cmd in ('diag app list', 'diag scan'):
        assert has(store.exec_command(cmd), 'incomplete'), cmd


# APPX has three tables, SENS two, XXXX no superblock left to read.
@pytest.mark.parametrize('name', ['APPX/1', 'SENS', 'XXXX/7'])
def test_deletes_nothing(store: Shell, name: str):
    before = diag_store.dump(store)
    lines = store.exec_command(f'diag app delete {name} yes')
    assert has(lines, 'cannot tell what each application owns'), lines
    assert not has(lines, 'destroyed') and not has(lines, "deleted '"), lines
    assert diag_store.dump(store) == before
