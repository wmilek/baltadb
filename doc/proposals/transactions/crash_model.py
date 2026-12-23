#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Randomised crash model for blob_db transactions.

Models only what decides which slots count: bucket logs of slots, compaction,
the two-sector master record log with rotation, and the mount rules. Payload
bytes, CRCs and the id ceilings are not modelled; a slot or a record is intact
or it is not.

Every flash write is a step. A run picks a random step to cut power at; the
write in progress lands, does not land, or tears. After the cut the store is
mounted and what it reads is compared with what the contract allows:

  - cut inside a single update or delete:  before or after it
  - cut inside a transaction:              before it
  - cut inside commit:                     before or after it, never between
  - no cut:                                exactly the last state

Optionally one fault is injected while the store is unmounted and no
transaction was in flight: the newest master record rots, the newest two do, or
the whole newest master sector is lost.

Usage: crash_model.py [runs] [seed]
"""

import random
import sys
from multiprocessing import Pool

IDS = 7
BUCKETS = 3
BUCKET_SLOTS = 9      # slots per bucket: small, so compaction is frequent
LOG_CAP = 12          # records per master sector: small, so it rotates often


class PowerCut(Exception):
    pass


class NoSpace(Exception):
    pass


class Slot:
    __slots__ = ("id", "val", "txn", "ok")

    def __init__(self, id_, val, txn, ok=True):
        self.id, self.val, self.txn, self.ok = id_, val, txn, ok   # val None: tombstone


class Rules:
    """One design variant."""

    def __init__(self, name, valid="equal", sweep=True, copies=2,
                 keep_old=True, reserve=6, confirm=True,
                 forward=True, newer=True, both=True, other=True):
        self.name = name
        self.valid = valid          # "equal": dead iff number == the open one
                                    # "le":    counts iff number <= committed
        self.sweep = sweep          # remove a dead transaction's slots
        self.copies = copies        # closing records written by a commit
        self.keep_old = keep_old    # compaction keeps what a rollback needs
        self.reserve = reserve      # begin rotates below this many free records
        self.confirm = confirm      # mount writes a closing record's missing copy
        self.forward = forward      # two bad records after an open one: committed
        self.newer = newer          # a higher number on flash: this one is closed
        self.both = both            # rotated since the opening record: the
                                    # second closing record rotates again
        self.other = other          # mount replaces a sector that still ends
                                    # on "open" beside a closing record


class Flash:
    def __init__(self):
        self.buckets = [[] for _ in range(BUCKETS)]
        # sector: [rot_gen, [(ok, tx_seq), ...]] or None when it reads corrupt
        self.master = [[2, [(True, 0)]], [1, [(True, 0)]]]


class Store:
    def __init__(self, flash, rules, rng):
        self.f, self.r, self.rng = flash, rules, rng
        self.steps_left = None      # steps until the power cut
        self.stats = {"compact": 0, "rotate": 0, "sweep": 0}
        self.open = False           # a transaction of this session is open
        self.began = False
        self.mount()

    # -- flash steps -------------------------------------------------------

    def step(self):
        """How the next write ends: 'ok', or for the cut, one of three."""
        if self.steps_left is None:
            return "ok"
        self.steps_left -= 1
        if self.steps_left > 0:
            return "ok"
        return self.rng.choice(("lost", "torn", "landed"))

    def write_slot(self, b, slot):
        how = self.step()
        if how in ("ok", "landed"):
            self.f.buckets[b].append(slot)
        elif how == "torn":
            self.f.buckets[b].append(Slot(slot.id, slot.val, slot.txn, ok=False))
        if how != "ok":
            raise PowerCut

    def replace_bucket(self, b, slots):
        how = self.step()           # atomic: UBI replace, or the scratch seal
        if how in ("ok", "landed"):
            self.f.buckets[b] = slots
        if how != "ok":
            raise PowerCut

    def master_commit(self, tx):
        sec = self.f.master[self.active]
        if len(sec[1]) >= LOG_CAP:
            self.rotate(tx)
            return
        how = self.step()
        if how in ("ok", "landed"):
            sec[1].append((True, tx))
        elif how == "torn":
            sec[1].append((False, None))
        if how != "ok":
            raise PowerCut
        self.tx = tx

    def rotate(self, tx):
        self.stats["rotate"] += 1
        other = 1 - self.active
        how = self.step()
        if how in ("ok", "landed"):
            self.f.master[other] = [self.gen + 1, [(True, tx)]]
        elif how == "torn":
            self.f.master[other] = None
        if how != "ok":
            raise PowerCut
        self.active, self.gen, self.tx = other, self.gen + 1, tx

    # -- mount -------------------------------------------------------------

    def mount(self):
        best = None
        for i, sec in sorted(enumerate(self.f.master),
                             key=lambda s: -(s[1][0] if s[1] else 0)):
            if sec is None:
                continue
            good = [n for n, (ok, _) in enumerate(sec[1]) if ok]
            if good:
                best = (i, sec[0], sec[1][good[-1]][1], len(sec[1]) - 1 - good[-1])
                break
        assert best, "no usable master"
        self.active, self.gen, self.tx, tail_bad = best
        self.open = self.began = False
        other_bad = self.f.master[1 - self.active] is None
        doubt = other_bad or tail_bad > 0 or \
            max(s[0] for s in self.f.master if s) != self.gen
        top = 0
        if doubt:
            # The doubt scan reads every slot anyway: numbers above the
            # master's mean a record was lost, so never issue them again.
            top = max([s.txn for b in self.f.buckets for s in b
                       if s.ok and s.txn is not None], default=0)
        if self.tx & 1 and tail_bad > 1 and self.r.forward:
            # A cut tears the last record only, and mount writes the next one
            # after its sweep, so the first bad record was once whole: either
            # the commit's, or written when nothing of the transaction is left.
            self.tx += 1
        if self.tx & 1 and top > self.tx and self.r.newer:
            # A later transaction left slots, and none begins before the one
            # ahead of it is closed: only the closing record is lost.
            self.tx += 1
        if self.tx & 1:
            self.finish_dead()
        tail = [t for ok, t in self.f.master[self.active][1] if ok][-2:]
        ends = [t for ok, t in (self.f.master[1 - self.active] or (0, []))[1] if ok]
        other_open = self.r.other and tail != [self.tx, self.tx] and \
            bool(ends) and ends[-1] & 1
        if doubt:
            tx = self.tx
            if top > tx:
                tx = top + 1 if top & 1 else top
            if other_bad or other_open:
                self.rotate(tx)
            else:
                self.master_commit(tx)
        elif other_open:
            self.rotate(self.tx)
        if self.r.confirm and self.r.copies > 1:
            # A cut between the two closing records leaves one of them.
            tail = [t for ok, t in self.f.master[self.active][1] if ok][-2:]
            if tail != [self.tx, self.tx]:
                self.master_commit(self.tx)

    # -- which slots count -------------------------------------------------

    def counts(self, s):
        if not s.ok:
            return False
        if s.txn is None or (self.open and self.began and s.txn == self.tx):
            return True
        if self.r.valid == "equal":
            return not (self.tx & 1 and s.txn == self.tx)
        committed = self.tx - 1 if self.tx & 1 else self.tx
        return s.txn <= committed

    def mine(self, s):
        return self.open and self.began and s.txn == self.tx

    def get(self, id_):
        for s in reversed(self.f.buckets[id_ % BUCKETS]):
            if s.id == id_ and self.counts(s):
                return s.val
        return None

    def view(self):
        return {i: v for i in range(IDS) if (v := self.get(i)) is not None}

    # -- compaction --------------------------------------------------------

    def compact(self, b, replacing=None):
        """@p replacing: the id about to get a new slot from the open
        transaction. Its earlier slot of that transaction goes now, so an id
        never needs room for three versions; if the append then fails, the
        caller has to abort."""
        self.stats["compact"] += 1
        out = []
        log = self.f.buckets[b]
        for n, s in enumerate(log):
            if not self.counts(s):
                continue
            later = [t for t in log[n + 1:] if t.id == s.id and self.counts(t)]
            mine = self.mine(s)
            if mine and s.id == replacing:
                continue
            if self.r.keep_old and not mine:
                # What a rollback of the open transaction would bring back.
                later = [t for t in later if not self.mine(t)]
            if later:
                continue
            if s.val is None and not (mine and self.r.keep_old):
                continue        # nothing older survives, so nothing to hide
            out.append(s)
        self.replace_bucket(b, out)

    def finish_dead(self):
        """Remove the slots of a transaction that never committed."""
        if self.r.sweep:
            self.stats["sweep"] += 1
            for b, log in enumerate(self.f.buckets):
                if any(s.ok and s.txn == self.tx for s in log):
                    self.compact(b)
        self.master_commit(self.tx + 1)

    # -- operations --------------------------------------------------------

    def append(self, id_, val):
        b = id_ % BUCKETS
        if self.open and not self.began:
            free = LOG_CAP - len(self.f.master[self.active][1])
            if free < self.r.reserve:
                self.rotate(self.tx + 1)
            else:
                self.master_commit(self.tx + 1)
            self.began = True
            self.open_gen = self.gen
        if len(self.f.buckets[b]) >= BUCKET_SLOTS:
            self.compact(b, id_ if self.open else None)
            if len(self.f.buckets[b]) >= BUCKET_SLOTS:
                raise NoSpace
        self.write_slot(b, Slot(id_, val, self.tx if self.open else None))

    def begin(self):
        self.open, self.began = True, False

    def commit(self):
        if self.began:
            tx = self.tx + 1
            self.master_commit(tx)
            if self.r.copies > 1:
                if self.r.both and self.gen != self.open_gen:
                    self.rotate(tx)     # the other sector ends on "open"
                else:
                    self.master_commit(tx)
        self.open = self.began = False

    def abort(self):
        began, self.open, self.began = self.began, False, False
        if began:
            self.finish_dead()

    def ceiling_record(self):
        """A record the id or nonce ceiling needs; may fall mid-window."""
        self.master_commit(self.tx)


def run(rules, rng, fault):
    """One history. Returns None, or a description of the violation."""
    flash = Flash()
    store = Store(flash, rules, rng)
    state = {}
    val = 0

    def random_op(want):
        nonlocal val
        id_ = rng.randrange(IDS)
        # The state after the write is noted first: a cut may let it land.
        if id_ in want and rng.random() < 0.25:
            want.pop(id_)
            store.append(id_, None)
        else:
            val += 1
            want[id_] = val
            store.append(id_, val)

    for _ in range(rng.randint(1, 4)):                    # power cycles
        store.steps_left = rng.randint(1, 90)
        cut = False
        allowed = [dict(state)]
        for _ in range(rng.randint(1, 14)):
            before = dict(state)
            try:
                kind = rng.random()
                if kind < 0.45:
                    want = dict(state)
                    allowed = [before, want]
                    try:
                        random_op(want)
                        state = want
                    except NoSpace:
                        pass
                elif kind < 0.9:
                    want = dict(state)
                    allowed = [before]
                    store.begin()
                    # Now and then one so long that the log rotates inside.
                    long = rng.random() < 0.15
                    try:
                        for _ in range(rng.randint(1, 6)):
                            random_op(want)
                            if rng.random() < 0.05:
                                store.ceiling_record()
                            for _ in range(rng.randint(0, 14) if long else 0):
                                store.ceiling_record()
                            if store.view() != want:
                                return "read inside a transaction is wrong"
                        full = False
                    except NoSpace:
                        full = True
                    if full or rng.random() < 0.2:
                        store.abort()
                    else:
                        allowed = [before, want]
                        store.commit()
                        state = want
                else:
                    allowed = [before]
                    store.ceiling_record()
                allowed = [dict(state)]
                if store.view() != state:
                    return "read in the same session is wrong"
            except PowerCut:
                cut = True
                break
        if not cut and fault:
            newest = max((i for i in (0, 1) if flash.master[i]),
                         key=lambda i: flash.master[i][0])
            other = flash.master[1 - newest]
            if fault == "record":
                sec = flash.master[newest]
                if len(sec[1]) > 1 or other:
                    sec[1][-1] = (False, None)
            elif fault == "pair":
                sec = flash.master[newest]
                if len(sec[1]) > 2 or other:
                    sec[1][-2:] = [(False, None)] * len(sec[1][-2:])
            elif fault == "sector" and other:
                flash.master[newest] = None
        # Recovery may be cut too, any number of times.
        while True:
            try:
                store = Store.__new__(Store)
                store.f, store.r, store.rng = flash, rules, rng
                store.stats = {"compact": 0, "rotate": 0, "sweep": 0}
                store.steps_left = rng.randint(1, 8) if rng.random() < 0.3 else None
                store.mount()
                break
            except PowerCut:
                pass
        store.steps_left = None
        got = store.view()
        if got not in allowed:
            what = "after a power cut" if cut else (
                "after losing one master " + fault if fault else "after a clean remount")
            return f"{what}: wrong state"
        state = got
    return None


VARIANTS = [
    Rules("proposed"),
    Rules("one closing record", copies=1),
    Rules("mount does not complete a pair of closing records", confirm=False),
    Rules("two bad records after an open one still roll back", forward=False),
    Rules("a higher number on flash proves nothing", newer=False),
    Rules("no sweep: a slot counts iff its number <= the committed one", valid="le", sweep=False),
    Rules("sweep, and a slot counts iff its number <= the committed one", valid="le"),
    Rules("compaction unaware of the open transaction", keep_old=False),
    Rules("begin does not reserve log room", reserve=0),
    Rules("the closing records stay in one sector", both=False),
    Rules("mount does not replace a sector that ends on an open one", other=False),
]


def cell(args):
    index, fault, runs, seed = args
    rng = random.Random(seed)
    return sum(run(VARIANTS[index], rng, fault) is not None for _ in range(runs))


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 20000
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    faults = (None, "record", "pair", "sector")
    jobs = [(i, f, runs, seed) for i in range(len(VARIANTS)) for f in faults]
    with Pool() as pool:
        bad = pool.map(cell, jobs, chunksize=1)
    print(f"{runs} histories per cell, seed {seed}; violations found\n")
    print(f"{'variant':68s} {'cuts only':>10s} {'1 record':>10s} "
          f"{'2 records':>10s} {'1 sector':>10s}")
    for i, rules in enumerate(VARIANTS):
        row = bad[i * len(faults):(i + 1) * len(faults)]
        print(f"{rules.name:68s}" + "".join(f" {n:10d}" for n in row))


if __name__ == "__main__":
    main()
