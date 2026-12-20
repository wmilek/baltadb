#!/usr/bin/env python3
# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0
"""Bucket-fill simulation behind doc/proposals/2026-12-20-volume-resize.md.

NOT project code and not built by CMake. It re-derives the capacity, balance
and write-cost figures of the proposal for each candidate id -> bucket
mapping and each rebalancing policy, so they can be checked rather than taken
on trust. The figures compare mappings; they do not predict a device.

Model: blob_db's bucket log reduced to what decides capacity and write cost.

- A bucket is one LEB of fixed capacity: LEB - 16 B header. A home whose
  header carries a redirect table loses 2q B more.
- A blob lives in the LEB its id maps to. A write is refused (-ENOSPC) when
  the live bytes of that one LEB would exceed its capacity. A refused id is
  spent: blob_db never reuses one.
- Deleted and moved-away bytes stay as garbage until a compaction. An append
  forces one when live + garbage + slot no longer fits, and it rewrites the
  LEB's live bytes (one erase).
- Writes are fresh-id inserts of independent sizes: no rebinds and no growth
  of existing blobs. Experiment 4 adds deletes. Experiment 5 rebalances a
  second time right after a grow, as the restart after a reboot does.
- Payloads above the configured maximum (segments) are not modelled.

"Full": the first time 10 of the last 1 000 writes have failed. Experiment 0
measures what that means. It probes the instantaneous failure rate (the
share of the next ids, each with a fresh size, that the store as it is
would refuse) on a grid of fills. It reports the rate at the stop, the fill
at which the mean rate crosses 1 %, and the first refusal. The stop sits
near a 1 % rate on 4 KB blocks. On 64 KB blocks a 1 000-write window spans
several points of fill, so the stop fires after the 1 % point, by an amount
that differs between mappings. Every figure is a mean over seeds; "holds" and fills also carry
the half-width of their 95 % interval.

Written bytes count what a resize or a move costs in flash writes: copies of
moved data, the commit rewrite of each home whose redirect table changed, and
the compactions that garbage left by a migration forces later. Ordinary
appends are not counted.

    python3 doc/proposals/resize/sim_resize.py            # 20 seeds, about 3 min on 4 cores
    python3 doc/proposals/resize/sim_resize.py --quick    # 2 seeds

Pure Python, standard library only.
"""

import argparse
import copy
import functools
import heapq
import math
import random
import statistics
import sys
from collections import defaultdict, deque
from multiprocessing import Pool

M64 = (1 << 64) - 1


# --- hashing -----------------------------------------------------------------

def mix64(x):
    """splitmix64 finaliser: sequential ids in, well-spread keys out."""
    x = (x + 0x9E3779B97F4A7C15) & M64
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & M64
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & M64
    return x ^ (x >> 31)


def jump(key, n):
    """Jump consistent hash (Lamping & Veach, 2014), integer form."""
    b, j = -1, 0
    while j < n:
        b = j
        key = (key * 2862933555777941757 + 1) & M64
        j = ((b + 1) << 31) // ((key >> 33) + 1)
    return b


# --- workloads ---------------------------------------------------------------

def slot_size(val_len, align=4):
    """blob_db slot: 4 B header + 8 B id + payload + 2 B CRC, write-aligned."""
    return (14 + val_len + align - 1) // align * align


class Fixed:
    def __init__(self, n):
        self.n = n

    def __call__(self, rng):
        return self.n


class LogNormal:
    def __init__(self, median, sigma, cap):
        self.mu, self.sigma, self.cap = math.log(median), sigma, cap

    def __call__(self, rng):
        return max(1, min(self.cap, int(rng.lognormvariate(self.mu, self.sigma))))


# A redirect record: a slot carrying (u, LEB) under a reserved id.
REC_SLOT = slot_size(4)

# UBI LEB = PEB - 128 B of UBI headers; bucket capacity = LEB - 16 B header.
CAP_4K = 4096 - 128 - 16
CAP_64K = 65536 - 128 - 16

# 2038 = 2048 PEBs - 3 for UBI - 4 spares - 3 (masters, scratch); 118 = 128 - 10.
WORKLOADS = {
    "4k64": ("4 KB blocks, 64 B payloads", 2038, CAP_4K, Fixed(64)),
    "4kmix": ("4 KB blocks, mixed payloads", 2038, CAP_4K,
              LogNormal(120, 1.0, 1962)),
    "64kmix": ("64 KB blocks, mixed payloads", 118, CAP_64K,
               LogNormal(400, 1.0, 16384)),
}

# Only for experiment 0: the 4 KB mixed profile with its tail cut at 512 B.
EXTRA_WORKLOADS = {
    "4kmix512": ("4 KB blocks, mixed payloads cut at 512 B", 2038, CAP_4K,
                 LogNormal(120, 1.0, 512)),
}


# --- the store ---------------------------------------------------------------

class Store:
    def __init__(self, sch, n0, cap, size_of, seed):
        self.sch, self.cap, self.size_of = sch, cap, size_of
        if hasattr(sch, "attach"):
            sch.attach(self)
        self.rng = random.Random(seed)
        self.load = [0] * n0
        self.garbage = [0] * n0
        self.live = {}
        self.nid = 2  # id 1 is the root
        self.sub_load = defaultdict(int) if hasattr(sch, "sub") else None
        self.moved = 0        # bytes whose LEB changed
        self.mig_written = 0  # copies, commit rewrites, room-making compactions
        self.cmp_written = 0  # compactions an append forced
        self.erases = 0       # LEB rewrites: commits, room-making, forced
        self.pending = set()  # homes whose redirect table changed

    def put(self):
        sz = slot_size(self.size_of(self.rng))
        i = self.nid
        self.nid += 1
        sch, load = self.sch, self.load
        b = sch.bucket(i)
        if load[b] + sz > sch.cap_of(b, self.cap):
            if not sch.onfull:
                return False
            sch.on_full(self, b, i, sz)
            b = sch.bucket(i)
            if load[b] + sz > sch.cap_of(b, self.cap):
                return False
        if load[b] + self.garbage[b] + sz > sch.cap_of(b, self.cap):
            self.cmp_written += load[b]
            self.erases += 1
            self.garbage[b] = 0
        load[b] += sz
        self.live[i] = sz
        if self.sub_load is not None:
            self.sub_load[sch.sub(i)] += sz
        return True

    def delete(self, i):
        sz = self.live.pop(i)
        b = self.sch.bucket(i)
        self.load[b] -= sz
        self.garbage[b] += sz
        if self.sub_load is not None:
            self.sub_load[self.sch.sub(i)] -= sz

    def fill(self, window=1000, fails=10):
        """Write fresh ids until 10 of the last 1 000 writes have failed."""
        recent = deque(maxlen=window)
        bad = 0
        while bad < fails:
            if len(recent) == window and not recent[0]:
                bad -= 1
            ok = self.put()
            recent.append(ok)
            bad += not ok

    def churn(self, rounds):
        """Replace `rounds` x the live set, one random delete and one fresh
        insert at a time. Returns bytes inserted, inserts done, refused."""
        keys = list(self.live)
        ins = done = refused = 0
        for _ in range(int(rounds * len(keys))):
            j = self.rng.randrange(len(keys))
            victim = keys[j]
            keys[j] = keys[-1]
            keys.pop()
            self.delete(victim)
            nid = self.nid
            if self.put():
                keys.append(nid)
                ins += self.live[nid]
                done += 1
            else:
                refused += 1
        return ins, done, refused

    def grow(self, n):
        n_old = len(self.load)
        self.load += [0] * (n - n_old)
        self.garbage += [0] * (n - n_old)
        return self.sch.resize(n, self, n_old)

    # sub-bucket moves (redirect) -------------------------------------------

    def move_sub(self, s, dst):
        """Copy sub-bucket s to dst and point its home's table there. The
        home is rewritten once per batch, in commit()."""
        sch = self.sch
        h, src, l = s[0], sch.where(s), self.sub_load[s]
        if dst != h:
            if self.load[dst] + self.garbage[dst] + l > sch.cap_of(dst, self.cap):
                self.mig_written += self.load[dst]  # step 1: make room
                self.erases += 1
                self.garbage[dst] = 0
            self.mig_written += l                   # step 2: the copies
        # else: moving home is one rewrite of h with the slots streamed in
        self.load[dst] += l
        self.load[src] -= l
        self.moved += l
        if sch.records and src == h and dst != h:
            # Commit by appending a redirect record to h: its copies of s
            # become garbage, folded away by h's next compaction.
            self.garbage[h] += l
            self.mig_written += REC_SLOT
            sch.relocate(s, dst)
            return
        if src != h:
            self.garbage[src] += l
        sch.relocate(s, dst)
        self.pending.add(h)

    def commit(self):
        """Step 3: rewrite each home whose table changed (drops its own
        moved-away slots and any garbage)."""
        for h in self.pending:
            self.mig_written += self.load[h]
            self.erases += 1
            self.garbage[h] = 0
        self.pending.clear()


def regrid(st, change):
    """Apply a mapping change to every live id, copy-out style: a moved id is
    copied to its new LEB and its old copy becomes garbage. Returns the old
    loads and, per LEB, the bytes an ascending in-place pass lands there
    before the LEB's own turn (see Rehash.resize)."""
    sch = st.sch
    before = {i: sch.bucket(i) for i in st.live}
    old_load = list(st.load)
    change()
    load = [0] * len(st.load)
    early = [0] * len(st.load)
    for i, sz in st.live.items():
        b = sch.bucket(i)
        load[b] += sz
        a = before[i]
        if b != a:
            st.moved += sz
            st.mig_written += sz
            st.garbage[a] += sz
            if a < b:
                early[b] += sz
    st.load = load
    return old_load, early


def over_cap(st):
    return sum(1 for b in range(len(st.load))
               if st.load[b] > st.sch.cap_of(b, st.cap))


# --- mappings ------------------------------------------------------------------
#
# Each is built for the bucket count the store was formatted with (n0) and
# answers bucket(id) for its current count. resize(n, st, n_old) changes the
# mapping, moves the data and returns how many LEBs end over capacity.

class Mapping:
    onfull = False

    def cap_of(self, b, cap):
        return cap


class Rehash(Mapping):
    """Today's mapping, id mod n. A resize re-places (nearly) everything."""
    name = "rehash: id mod n"

    def __init__(self, n0, seed=0):
        self.n = n0

    def bucket(self, i):
        return i % self.n

    def resize(self, n, st, n_old):
        old_load, early = regrid(st, lambda: setattr(self, "n", n))
        # In place, sources taken in ascending order: a LEB keeps its old
        # contents until its own turn while earlier sources land on top.
        return sum(1 for b in range(n)
                   if max(st.load[b], old_load[b] + early[b]) > st.cap)


class Linear(Mapping):
    """Linear hashing over base n0: bucket s splits into s and s + m."""
    name = "linear hashing"

    def __init__(self, n0, seed=0):
        self.n0 = self.n = n0

    def bucket(self, i):
        m = self.n0
        while 2 * m <= self.n:
            m *= 2
        b = i % (2 * m)
        return b if b < self.n else i % m

    def resize(self, n, st, n_old):
        regrid(st, lambda: setattr(self, "n", n))
        return over_cap(st)


class Jump(Mapping):
    """Jump hash from format onwards: never id mod n, even unresized."""
    name = "jump hash"

    def __init__(self, n0, seed=0):
        self.n = n0
        self.memo = {}

    def bucket(self, i):
        b = self.memo.get(i)
        if b is None:
            b = self.memo[i] = jump(mix64(i), self.n)
        return b

    def resize(self, n, st, n_old):
        def change():
            self.n = n
            self.memo = {}
        regrid(st, change)
        return over_cap(st)


class AnchoredJump(Mapping):
    """id mod n0, except that an id with jump(id, n) >= n0 lives in that new
    bucket. Exactly today's mapping until the first resize."""
    name = "anchored jump"

    def __init__(self, n0, seed=0):
        self.n0 = self.n = n0
        self.memo = {}

    def bucket(self, i):
        if self.n == self.n0:
            return i % self.n0
        b = self.memo.get(i)
        if b is None:
            j = jump(mix64(i), self.n)
            b = self.memo[i] = i % self.n0 if j < self.n0 else j
        return b

    def resize(self, n, st, n_old):
        def change():
            self.n = n
            self.memo = {}
        regrid(st, change)
        return over_cap(st)


class EpochNew(Mapping):
    """No data moves: ids allocated after a grow go to the new LEBs only."""
    name = "epoch: new ids to new LEBs"

    def __init__(self, n0, seed=0):
        self.epochs = [(0, 0, n0)]  # (first id, lo, hi)

    def bucket(self, i):
        for start, lo, hi in reversed(self.epochs):
            if i >= start:
                return lo + i % (hi - lo)

    def resize(self, n, st, n_old):
        if n > n_old:
            self.epochs.append((st.nid, n_old, n))
        return 0


class EpochAll(Mapping):
    """No data moves: ids allocated after a grow use id mod n over all LEBs;
    older ids keep the count of their epoch."""
    name = "epoch: new ids over all LEBs"

    def __init__(self, n0, seed=0):
        self.epochs = [(0, n0)]  # (first id, n)

    def bucket(self, i):
        for start, n in reversed(self.epochs):
            if i >= start:
                return i % n

    def resize(self, n, st, n_old):
        self.epochs.append((st.nid, n))
        return 0


class Emptiest(Mapping):
    """An oracle, for experiment 0 only: each fresh id goes to the LEB with
    the fewest live bytes. It shows what perfect byte balance at placement
    would give; it needs a global view no device rule has."""
    name = "emptiest LEB (oracle)"

    def __init__(self, n0, seed=0):
        self.n = n0
        self.memo = {}
        self.heap = None
        self.st = None

    def attach(self, st):
        self.st = st

    def bucket(self, i):
        b = self.memo.get(i)
        if b is not None:
            return b
        load = self.st.load
        if self.heap is None:
            self.heap = [(load[x], x) for x in range(len(load))]
            heapq.heapify(self.heap)
        while True:
            lb, x = self.heap[0]
            if lb == load[x]:
                break
            heapq.heapreplace(self.heap, (load[x], x))
        # The LEB is chosen now; put() then adds the slot to it.
        heapq.heapreplace(self.heap, (lb + 0.5, x))  # stale until re-read
        self.memo[i] = x
        return x

    def resize(self, n, st, n_old):
        raise NotImplementedError("experiment 0 only")


class Redirect(Mapping):
    """q sub-buckets per home; a home's header says where each one lives.

    Sub-bucket of id: (h, u) = (id mod n0, (id div n0) mod q). Sequential ids
    round-robin over the homes and, within a home, over its sub-buckets: a
    sub-bucket is a round class, so the next rounds of ids land in the same
    u of every home. A sub-bucket lives in exactly one LEB, its home or any
    other (the ownership rule: a slot is live only in loc(id)).

    policy  'greedy': at a resize, move the largest sub-bucket of the fullest
                      LEB to the emptiest LEB while that lowers the maximum
                      (global heaps over current bytes: O(n0 q) RAM; a
                      reference, not something blob_db would do).
            'stream': the proposed rebalance, two passes in LEB order with
                      O(q) RAM; see stream().
            None:     a resize only adds empty LEBs.
    onfull: a write that finds its LEB full first moves one sub-bucket out
            of that LEB to the emptiest of d random LEBs (O(1) RAM).
    records: a move out of a home commits by appending a redirect record to
            the home instead of rewriting it; the home's next compaction
            folds the records into its header. Other moves rewrite the home.
    each:   the stream rebalance commits after every move instead of once
            per source (one home rewrite per move, not per home touched).
    blind:  the stream rebalance keeps no per-LEB state, as a device with
            O(q) RAM would: a sub-bucket hosted away from its home with no
            live slot yet is visible only in its home's table, so it is left
            out of its host's projection and is never shed.
    """

    def __init__(self, n0, q=16, policy="stream", onfull=False, d=4,
                 records=False, each=False, blind=False, seed=0):
        self.n0, self.q, self.n = n0, q, n0
        self.policy, self.onfull, self.d = policy, onfull, d
        self.records, self.each, self.blind = records, each, blind
        self.rng = random.Random(seed * 7919 + 17)
        self.loc = {}                   # (h, u) -> LEB, for sub-buckets away
        self.away = [0] * n0            # per home: sub-buckets away
        self.hosted = defaultdict(set)  # LEB -> sub-buckets of other homes
        bits = ["redirect q=%d" % q]
        if policy:
            bits.append(policy)
        if onfull:
            bits.append("move-on-full d=%d" % d)
        if records:
            bits.append("records")
        if each:
            bits.append("a commit per move")
        if blind:
            bits.append("no per-LEB state")
        self.name = ", ".join(bits)

    def sub(self, i):
        return i % self.n0, (i // self.n0) % self.q

    def bucket(self, i):
        h = i % self.n0
        if self.away[h]:
            return self.loc.get((h, (i // self.n0) % self.q), h)
        return h

    def where(self, s):
        return self.loc.get(s, s[0])

    def cap_of(self, b, cap):
        return cap - 2 * self.q if b < self.n0 and self.away[b] else cap

    def served(self, b):
        own = [] if b >= self.n0 else \
            [(b, u) for u in range(self.q) if self.where((b, u)) == b]
        return own + list(self.hosted[b])

    def visible(self, st, b):
        """What a pass that reads LEB b alone sees it serve (see blind)."""
        out = self.served(b)
        if self.blind:
            out = [s for s in out if s[0] == b or st.sub_load.get(s, 0) > 0]
        return out

    def relocate(self, s, dst):
        h, src = s[0], self.where(s)
        if src != h:
            self.hosted[src].discard(s)
        if dst == h:
            self.loc.pop(s, None)
        else:
            self.loc[s] = dst
            self.hosted[dst].add(s)
        self.away[h] += (dst != h) - (src != h)

    def fits(self, st, dst, l):
        return st.load[dst] + l <= self.cap_of(dst, st.cap)

    def table_ok(self, st, s, dst):
        """A home that starts redirecting must still fit its 16 + 2q B header."""
        h = s[0]
        if self.away[h] or dst == h:
            return True
        left = st.load[h] - (st.sub_load.get(s, 0) if self.where(s) == h else 0)
        return left <= st.cap - 2 * self.q

    def resize(self, n, st, n_old):
        self.n = n
        if self.policy == "greedy":
            self.greedy(st)
        elif self.policy == "stream":
            self.stream(st)
        return over_cap(st)

    def greedy(self, st):
        n, load, sl = self.n, st.load, st.sub_load
        members = [[] for _ in range(n)]
        for s, l in sl.items():
            if l > 0:
                members[self.where(s)].append(s)
        fullest = [(-load[b], b) for b in range(n)]
        heapq.heapify(fullest)
        hosts = [(load[b], b) for b in range(n)]
        heapq.heapify(hosts)
        while fullest and hosts:
            neg, src = fullest[0]
            if -neg != load[src]:
                heapq.heapreplace(fullest, (-load[src], src))
                continue
            dl, dst = hosts[0]
            if dl != load[dst]:
                heapq.heapreplace(hosts, (load[dst], dst))
                continue
            best, bl = None, -1
            if dst != src:
                for s in members[src]:
                    l = sl[s]
                    if l > bl and load[dst] + l < load[src] and \
                            self.fits(st, dst, l) and self.table_ok(st, s, dst):
                        best, bl = s, l
            if best is None:
                heapq.heappop(fullest)
                continue
            members[src].remove(best)
            members[dst].append(best)
            st.move_sub(best, dst)
            heapq.heapreplace(fullest, (-load[src], src))
            heapq.heappush(fullest, (-load[dst], dst))
            heapq.heapreplace(hosts, (load[dst], dst))
            heapq.heappush(hosts, (load[src], src))  # src got emptier
        st.commit()

    WINDOW = 8

    def stream(self, st, sweeps=2):
        """The proposed rebalance: O(q) RAM, every LEB read 1 + sweeps times.

        Pass 1 sums, over every LEB, its live bytes and the inflow it will
        take before the store is full again, and from those the total excess
        over a balanced share and the total room below it. Inflow is known
        without a table: the next id is the id ceiling, so the next rounds go
        to sub-buckets u = r, r+1, ... of every home, at about the mean slot
        size each.

        A sweep visits the LEBs in order. One over its share sheds its part
        of the excess, fewest current bytes first, into the first LEB at or
        after a forward-only cursor that has room for it. Whole sub-buckets
        do not pack exactly and the room is often just enough, so the part
        is the share of the excess still to come that the room still ahead
        can take, carried over between LEBs so that the sheds add up: a
        shortfall is spread over every source rather than left to the last
        ones. Each source is committed before the next: one rewrite per home
        touched per source. A second sweep hands on what is still over its
        share."""
        n, n0, q, cap = self.n, self.n0, self.q, st.cap
        load, sl = st.load, st.sub_load
        if not st.live:
            return
        D = sum(load)
        C = sum(self.cap_of(b, cap) for b in range(n))
        m = D / len(st.live)
        H = max(0.0, (C - D) / (n0 * m))  # rounds of ids until full again
        whole = int(H)
        r = st.nid // n0
        base, extra = divmod(whole, q)
        wu = [base * m] * q
        for t in range(extra):
            wu[(r + t) % q] += m
        wu[(r + whole) % q] += (H - whole) * m
        serve = [self.visible(st, b) for b in range(n)]
        proj = [load[b] + sum(wu[s[1]] for s in serve[b]) for b in range(n)]
        P = sum(proj)
        tgt = [P * self.cap_of(b, cap) / C for b in range(n)]
        for _ in range(sweeps):
            E = sum(max(0.0, proj[b] - tgt[b]) for b in range(n))
            R = sum(max(0.0, tgt[b] - proj[b]) for b in range(n))
            if E <= m or R <= m:
                return
            self.sweep(st, serve, proj, tgt, wu, m, E, R)

    def sweep(self, st, serve, proj, tgt, wu, m, E, R):
        n, sl = self.n, st.sub_load
        carry, c = 0.0, 0
        for b in range(n):
            ex = proj[b] - tgt[b]
            if ex <= 0:
                continue
            carry += ex * min(1.0, max(0.0, R) / E)
            E -= ex
            cands = sorted((s for s in serve[b] if self.where(s) == b and
                            sl.get(s, 0) + wu[s[1]] > 0),
                           key=lambda s: (sl.get(s, 0), wu[s[1]]))
            for j, s in enumerate(cands):
                l = sl.get(s, 0)
                w = l + wu[s[1]]
                if carry < w / 2:
                    continue
                # The cursor passes a LEB once it has no room for the
                # smallest sub-bucket this source has left; that room is
                # lost to this sweep. A destination never goes over its
                # share: the sub-buckets it takes are those receiving the
                # next ids, so an overshoot would fill it early, not late.
                wmin = min(sl.get(x, 0) + wu[x[1]] for x in cands[j:])
                while c < n and tgt[c] - proj[c] < wmin:
                    if c > b:
                        R -= max(0.0, tgt[c] - proj[c])
                    c += 1
                dst = None
                for d in range(c, min(n, c + self.WINDOW)):
                    if d != b and proj[d] + w <= tgt[d] and \
                            self.fits(st, d, l) and self.table_ok(st, s, d):
                        dst = d
                        break
                if dst is None:
                    continue
                st.move_sub(s, dst)
                if self.each:
                    st.commit()
                proj[b] -= w
                proj[dst] += w
                carry -= w
                R -= w
                serve[dst].append(s)
                if proj[b] <= tgt[b] or carry < m:
                    break
            st.commit()

    def dry_on_full(self, st, L, i, need, rng):
        """Whether put() would succeed after on_full(), changing nothing."""
        n = self.n
        cands = [x for x in (rng.randrange(n) for _ in range(self.d))
                 if x != L]
        if not cands:
            return False
        dst = min(cands, key=lambda x: st.load[x] / self.cap_of(x, st.cap))
        s_new = self.sub(i)
        best, bl = None, 0
        for s in self.served(L):
            l = st.sub_load.get(s, 0) + (need if s == s_new else 0)
            if l > bl and st.load[dst] + l <= self.cap_of(dst, st.cap) and \
                    st.load[dst] + l < st.load[L] + need and \
                    self.table_ok(st, s, dst):
                best, bl = s, l
        if best is None:
            return False
        h, l = best[0], st.sub_load.get(best, 0)
        away_h = self.away[h] + (dst != h) - (self.where(best) != h)

        def cap_after(b):
            if b < self.n0 and (away_h if b == h else self.away[b]):
                return st.cap - 2 * self.q
            return st.cap
        if best == s_new:
            return st.load[dst] + l + need <= cap_after(dst)
        return st.load[L] - l + need <= cap_after(L)

    def on_full(self, st, L, i, need):
        n = self.n
        cands = [x for x in (self.rng.randrange(n) for _ in range(self.d))
                 if x != L]
        if not cands:
            return
        dst = min(cands, key=lambda x: st.load[x] / self.cap_of(x, st.cap))
        s_new = self.sub(i)
        best, bl = None, 0
        for s in self.served(L):
            l = st.sub_load.get(s, 0) + (need if s == s_new else 0)
            if l > bl and st.load[dst] + l <= self.cap_of(dst, st.cap) and \
                    st.load[dst] + l < st.load[L] + need and \
                    self.table_ok(st, s, dst):
                best, bl = s, l
        if best is not None:
            st.move_sub(best, dst)
            st.commit()


MAPPINGS = {
    "rehash": functools.partial(Rehash),
    "linear": functools.partial(Linear),
    "jump": functools.partial(Jump),
    "anchored": functools.partial(AnchoredJump),
    "epoch-new": functools.partial(EpochNew),
    "epoch-all": functools.partial(EpochAll),
    "r16-greedy": functools.partial(Redirect, q=16, policy="greedy"),
    "r16-stream": functools.partial(Redirect, q=16, policy="stream"),
    "r32-stream": functools.partial(Redirect, q=32, policy="stream"),
    "r16-onfull1": functools.partial(Redirect, q=16, policy=None, onfull=True, d=1),
    "r16-onfull2": functools.partial(Redirect, q=16, policy=None, onfull=True, d=2),
    "r16-onfull4": functools.partial(Redirect, q=16, policy=None, onfull=True, d=4),
    "r16-stream-onfull": functools.partial(Redirect, q=16, policy="stream",
                                           onfull=True, d=4),
    "r32-stream-onfull": functools.partial(Redirect, q=32, policy="stream",
                                           onfull=True, d=4),
    "r16-stream-onfull-each": functools.partial(Redirect, q=16, policy="stream",
                                                onfull=True, d=4, each=True),
    "r16-stream-onfull-blind": functools.partial(Redirect, q=16, policy="stream",
                                                 onfull=True, d=4, blind=True),
    "emptiest": functools.partial(Emptiest),
    "r16-onfull4-rec": functools.partial(Redirect, q=16, policy=None, onfull=True,
                                         d=4, records=True),
    "r16-stream-onfull-rec": functools.partial(Redirect, q=16, policy="stream",
                                               onfull=True, d=4, records=True),
}


def name_of(mk):
    return MAPPINGS[mk](16).name


def new_store(wl, mk, seed, n0=None):
    _, n_wl, cap, size_of = WORKLOADS.get(wl) or EXTRA_WORKLOADS[wl]
    n0 = n0 or n_wl
    return Store(MAPPINGS[mk](n0, seed=seed), n0, cap, size_of, seed), n0, cap


def hosted_share(st):
    """Share of live ids whose LEB is not their home id mod n0: the ids a
    get reaches through a second header (redirect only)."""
    sch = st.sch
    if not isinstance(sch, Redirect) or not st.live:
        return 0.0
    n0 = sch.n0
    return sum(1 for i in st.live if sch.bucket(i) != i % n0) / len(st.live)


# --- experiments ---------------------------------------------------------------

def grow_full(wl, mk, k, seed):
    """Fill until full, grow by k LEBs, fill until full again. Moved and
    written are both counted to the end of the refill, so they include the
    moves move-on-full makes during it."""
    st, n0, cap = new_store(wl, mk, seed)
    st.fill()
    d0 = sum(st.load)
    h0 = hosted_share(st)
    m0, w0, e0 = st.moved, st.mig_written + st.cmp_written, st.erases
    over = st.grow(n0 + k)
    moved_grow = st.moved - m0
    written_grow = st.mig_written + st.cmp_written - w0
    rewrites_grow = st.erases - e0
    st.fill()
    d1 = sum(st.load)
    return dict(fill0=d0 / (n0 * cap), holds=d1 / d0,
                fill1=d1 / ((n0 + k) * cap), moved=(st.moved - m0) / d0,
                moved_grow=moved_grow / d0, written_grow=written_grow / d0,
                rewrites_grow=rewrites_grow, data0=d0,
                written=(st.mig_written + st.cmp_written - w0) / d0, over=over,
                hosted0=h0, hosted1=hosted_share(st))


PROBE_WRITES = 400
PROBE_STEP = 0.005


def probe(st, rng):
    """Instantaneous failure rate: of the next max(400, 2 n) ids, each with
    a fresh random size, the share that put() would refuse in the store as
    it is now. Nothing is written, so the store does not fill during the
    probe; move-on-full is evaluated as a dry run."""
    sch = st.sch
    k = max(PROBE_WRITES, 2 * len(st.load))
    if isinstance(sch, Emptiest):
        bmin = min(range(len(st.load)), key=st.load.__getitem__)
        where = lambda i: bmin  # noqa: E731
    else:
        where = sch.bucket
    fails = 0
    for t in range(k):
        i = st.nid + t
        sz = slot_size(st.size_of(rng))
        b = where(i)
        if st.load[b] + sz <= sch.cap_of(b, st.cap):
            continue
        if sch.onfull and sch.dry_on_full(st, b, i, sz, rng):
            continue
        fails += 1
    return fails / k


def how_full(wl, mk, seed):
    """Experiment 0. Fill with fresh ids as fill() does, and record: the fill
    at the first refused write; the fill, failure rate, load CV and slots per
    LEB when the stop rule fires; and the probed failure rate on a grid of
    fills (every PROBE_STEP of capacity from the first refusal on), until the
    stop rule has fired and the rate has reached 3 %."""
    st, n0, cap = new_store(wl, mk, seed)
    prng = random.Random(seed + 1000003)
    C = n0 * cap
    recent = deque(maxlen=1000)
    bad = 0
    data = 0
    first = stop = None
    grid = {}
    nxt = None
    while True:
        if len(recent) == 1000 and not recent[0]:
            bad -= 1
        before = st.nid
        ok = st.put()
        recent.append(ok)
        bad += not ok
        if ok:
            data += st.live[before]
        if not ok and first is None:
            first = data / C
            nxt = math.floor(first / PROBE_STEP) * PROBE_STEP + PROBE_STEP
        if stop is None and bad >= 10:
            loads = st.load
            mu = statistics.mean(loads)
            stop = dict(fill=sum(loads) / C, rate=probe(st, prng),
                        cv=statistics.pstdev(loads) / mu if mu else 0.0,
                        slots=len(st.live) / n0)
        if nxt is not None and data / C >= nxt:
            r = probe(st, prng)
            grid[round(nxt / PROBE_STEP)] = r
            nxt += PROBE_STEP
            if stop is not None and r >= 0.03:
                break
        if bad >= 100:  # 10 % of recent writes refused: far past any 1 %
            break
    return dict(first=first, stop_fill=stop["fill"], stop_rate=stop["rate"],
                cv=stop["cv"], slots=stop["slots"], grid=grid)


def on_demand(mk, n_start, n_max, seed, wl="4kmix", step=0.25):
    """Format at n_start LEBs; each time the store is full grow by `step` of
    its size, up to n_max. Fill at every full point; writes in all."""
    st, _, cap = new_store(wl, mk, seed, n0=n_start)
    n, grows, over, fills = n_start, 0, 0, []
    while True:
        st.fill()
        fills.append(sum(st.load) / (n * cap))
        if n >= n_max:
            break
        n = min(n_max, n + max(1, round(n * step)))
        was = {b for b in range(len(st.load))
               if st.load[b] > st.sch.cap_of(b, cap)}
        r = st.grow(n)
        if isinstance(st.sch, Rehash):
            over += r  # as in experiment 1: LEBs the in-place pass overfills
        else:
            over += sum(1 for b in range(n) if b not in was and
                        st.load[b] > st.sch.cap_of(b, cap))
        grows += 1
    data = sum(st.load)
    return dict(fill=fills[-1], mean_fill=sum(fills) / len(fills),
                moved=st.moved / data,
                written=(st.mig_written + st.cmp_written) / data,
                grows=grows, over=over, erases=st.erases / n,
                hosted=hosted_share(st))


def rebalance_again(wl, mk, k, seed):
    """Experiment 5. Fill until full and grow by k LEBs (the grow runs the
    rebalance). Then rebalance once more at the same size, as the restart
    after a reboot does (the device keeps no progress across one), with the
    exact per-LEB projection and with no per-LEB state; fill each until
    full. Also the share of hosted sub-buckets that hold no live slot when
    the second pass starts: the ones a pass without per-LEB state cannot
    see."""
    st, n0, cap = new_store(wl, mk, seed)
    st.fill()
    d0 = sum(st.load)
    st.grow(n0 + k)
    away = list(st.sch.loc)
    empty = sum(1 for sb in away if st.sub_load.get(sb, 0) <= 0)
    out = dict(empty=empty / len(away) if away else 0.0)
    for blind in (False, True):
        t = copy.deepcopy(st)
        t.sch.blind = blind
        t.grow(n0 + k)
        t.fill()
        out["blind" if blind else "exact"] = sum(t.load) / d0
    out["diff"] = out["blind"] - out["exact"]
    return out


def no_resize(wl, mk, seed, rebalance):
    """Fill until full; optionally rebalance once at the same size and fill
    until full again."""
    st, n0, cap = new_store(wl, mk, seed)
    st.fill()
    if rebalance:
        st.grow(n0)
        st.fill()
    d1 = sum(st.load)
    return dict(fill1=d1 / (n0 * cap), moved=st.moved / d1,
                written=(st.mig_written + st.cmp_written) / d1)


def grow_churn(wl, mk, k, seed):
    """Fill until full, grow by k LEBs, replace 2x the live set (random
    delete + fresh insert), fill until full again."""
    st, n0, cap = new_store(wl, mk, seed)
    st.fill()
    d0 = sum(st.load)
    st.grow(n0 + k)
    mw = st.mig_written
    ins, done, refused = st.churn(2.0)
    churn_moves = st.mig_written - mw
    st.fill()
    d1 = sum(st.load)
    return dict(holds=d1 / d0, fill1=d1 / ((n0 + k) * cap),
                refused=refused / max(1, done + refused),
                per_ins=churn_moves / max(1, ins))


def run_task(task):
    fn, args = task
    return task, globals()[fn](*args)


T95 = {1: 12.71, 2: 4.30, 3: 3.18, 4: 2.78, 5: 2.57, 6: 2.45, 7: 2.36,
       8: 2.31, 9: 2.26, 10: 2.23, 11: 2.20, 12: 2.18, 13: 2.16, 14: 2.14,
       15: 2.13, 16: 2.12, 17: 2.11, 18: 2.10, 19: 2.09, 20: 2.09, 24: 2.06,
       29: 2.05}


def mean_ci(xs):
    m = statistics.mean(xs)
    if len(xs) < 2:
        return m, float("nan")
    return m, T95.get(len(xs) - 1, 2.0) * statistics.stdev(xs) / math.sqrt(len(xs))


class Results:
    def __init__(self, rows):
        self.rows = rows

    def get(self, fn, args, key, seeds):
        return mean_ci([self.rows[(fn, args + (s,))][key] for s in seeds])

    def get_nr(self, wl, mk, rb, key, seeds):
        return mean_ci([self.rows[("no_resize", (wl, mk, s, rb))][key]
                        for s in seeds])


E1_MAPS = ["rehash", "linear", "jump", "anchored", "epoch-new", "epoch-all",
           "r16-greedy", "r16-stream", "r32-stream", "r16-onfull4",
           "r16-stream-onfull", "r16-stream-onfull-each",
           "r16-stream-onfull-blind", "r32-stream-onfull",
           "r16-stream-onfull-rec"]
E1_GROWS = [0.10, 0.25, 0.50, 1.00]
E2_MAPS = ["rehash", "linear", "jump", "anchored", "epoch-new", "epoch-all",
           "r16-greedy", "r16-stream", "r16-stream-onfull", "r16-stream-onfull-each",
           "r16-stream-onfull-blind", "r32-stream-onfull",
           "r16-stream-onfull-rec"]
E3_MAPS = [("rehash", False), ("r16-stream", True), ("r32-stream", True),
           ("r16-onfull1", False), ("r16-onfull2", False), ("r16-onfull4", False),
           ("r16-onfull4-rec", False)]
E4_MAPS = ["rehash", "linear", "anchored", "epoch-new", "epoch-all",
           "r16-stream", "r16-stream-onfull", "r16-stream-onfull-rec"]
E4_GROWS = [0.25, 1.00]
E0_RUNS = [("4kmix", "rehash"), ("4kmix", "emptiest"), ("4kmix512", "rehash"),
           ("4kmix", "r16-onfull4"), ("64kmix", "rehash"),
           ("64kmix", "r16-onfull4")]


def tasks(seeds):
    out = []
    for wl, mk in E0_RUNS:
        for s in seeds:
            out.append(("how_full", (wl, mk, s)))
    for wl in WORKLOADS:
        n0 = WORKLOADS[wl][1]
        for mk in E1_MAPS:
            for g in E1_GROWS:
                for s in seeds:
                    out.append(("grow_full", (wl, mk, round(n0 * g), s)))
        for g in (0.49, 0.99):  # rehash off its special ratios
            for s in seeds:
                out.append(("grow_full", (wl, "rehash", round(n0 * g), s)))
        for mk, rb in E3_MAPS:
            for s in seeds:
                out.append(("no_resize", (wl, mk, s, rb)))
    for mk in E2_MAPS:
        for n_max in (2038, 1600):
            for s in seeds:
                out.append(("on_demand", (mk, 509, n_max, s)))
    for wl in ("4kmix", "64kmix"):
        n0 = WORKLOADS[wl][1]
        for g in E1_GROWS:
            for s in seeds:
                out.append(("rebalance_again",
                            (wl, "r16-stream-onfull", round(n0 * g), s)))
        for mk in E4_MAPS:
            for g in E4_GROWS:
                for s in seeds:
                    out.append(("grow_churn", (wl, mk, round(n0 * g), s)))
    # the slow ones first, so the pool ends evenly
    out.sort(key=lambda t: (t[0] != "how_full", t[1][0] != "4k64",
                            t[0] != "grow_full"))
    return out


def pct(x):
    return "%.0f %%" % (100 * x)


def crossing(grids, level):
    """Fill at which the mean over seeds of the probed failure rate first
    reaches `level`, interpolated between grid points. A seed counts 0 below
    its first probe (it had refused nothing yet) and its last rate above its
    last probe."""
    lo = min(min(g) for g in grids if g)
    hi = max(max(g) for g in grids if g)
    prev = None
    for k in range(lo, hi + 1):
        vals = []
        for g in grids:
            if not g or k < min(g):
                vals.append(0.0)
            elif k > max(g):
                vals.append(g[max(g)])
            else:
                vals.append(g.get(k, 0.0))
        m = sum(vals) / len(vals)
        if m >= level:
            if prev is None:
                return k * PROBE_STEP
            pk, pm = prev
            return (pk + (level - pm) / (m - pm) * (k - pk)) * PROBE_STEP
        prev = (k, m)
    return None


def report(res, seeds):
    S = list(seeds)
    w = print
    w("# Results of sim_resize.py, %d seeds\n" % len(S))
    w("Generated by `python3 doc/proposals/resize/sim_resize.py%s`; the"
      % ("" if len(S) == 20 else " --seeds %d" % len(S)))
    w("module docstring states the model. Means over seeds; ± is the")
    w("half-width of the 95 % interval of the mean.\n")

    w("## Experiment 0: how full is full\n")
    w("Fill with fresh ids. **first refusal**: fill at the first refused")
    w("write. **at the stop rule** (10 of the last 1 000 writes refused, the")
    w("\"full\" of every other experiment): fill, the probed failure rate,")
    w("the coefficient of variation of LEB loads and the live slots per LEB.")
    w("**fill at 1 %**: where the mean over seeds of the probed failure rate")
    w("crosses 1 %%. A probe draws a fresh size for each of the next max(%d,"
      % PROBE_WRITES)
    w("2 n) ids and counts the share put() would refuse in the store as it")
    w("is, writing nothing (move-on-full as a dry run); probes run every")
    w("%.1f %% of capacity from the first refusal on. The emptiest-LEB" %
      (100 * PROBE_STEP))
    w("mapping is an oracle, not a device rule.\n")
    w("| workload | mapping | first refusal | fill at stop | rate at stop | "
      "fill at 1 % | load CV | slots per LEB |")
    w("|---|---|--:|--:|--:|--:|--:|--:|")
    for wl, mk in E0_RUNS:
        label = (WORKLOADS.get(wl) or EXTRA_WORKLOADS[wl])[0]
        a = (wl, mk)
        fr = res.get("how_full", a, "first", S)[0]
        sf, sh = res.get("how_full", a, "stop_fill", S)
        sr = res.get("how_full", a, "stop_rate", S)[0]
        cv = [res.rows[("how_full", a + (x,))]["cv"] for x in S]
        sl = res.get("how_full", a, "slots", S)[0]
        x1 = crossing([res.rows[("how_full", a + (x,))]["grid"] for x in S],
                      0.01)
        w("| %s | %s | %s | %s ±%.0f | %.1f %% | %s | %.2f-%.2f | %.1f |" % (
            label, name_of(mk), pct(fr), pct(sf), 100 * sh, 100 * sr,
            "-" if x1 is None else pct(x1), min(cv), max(cv), sl))
    w("")

    w("## Experiment 1: grow a full store once\n")
    w("Fill with fresh ids until full, grow by k LEBs, fill until full again.")
    w("**holds**: data held when full again ÷ data held when full before. The")
    w("growth factor keeps the fill as it was; a mapping that starts below its")
    w("best fill can exceed it, because the grow also rebalances or because")
    w("new ids go to empty LEBs. **fill after**: data ÷ capacity of the")
    w("grown store when full again. **moved**: bytes whose LEB changed, from")
    w("the grow to the end of the refill (so including the moves move-on-full")
    w("makes during the refill). **written**: moved copies + commit rewrites")
    w("of homes + compactions the migration's garbage forced during the")
    w("refill. Moved and written are ÷ data before the grow.\n")
    for wl, (label, n0, cap, _) in WORKLOADS.items():
        ks = [round(n0 * g) for g in E1_GROWS]
        hdr = " | ".join("+%d %% (%.2f×)" % (round(100 * g), 1 + k / n0)
                         for g, k in zip(E1_GROWS, ks))
        w("### %s, %d LEBs of %d B\n" % (label, n0, cap))
        w("**holds**\n")
        w("| mapping | full before | %s |" % hdr)
        w("|---|--:|" + "--:|" * len(ks))
        for mk in E1_MAPS:
            f0, fh = res.get("grow_full", (wl, mk, ks[0]), "fill0", S)
            cells = []
            for k in ks:
                m, h = res.get("grow_full", (wl, mk, k), "holds", S)
                cells.append("%.2f ±%.2f" % (m, h))
            w("| %s | %s ±%.0f | %s |" % (name_of(mk), pct(f0), 100 * fh,
                                          " | ".join(cells)))
        w("\n**fill after · moved · written** (LEBs over capacity)\n")
        w("| mapping | %s |" % hdr)
        w("|---|" + "--:|" * len(ks))
        for mk in E1_MAPS:
            cells = []
            for k in ks:
                f1 = res.get("grow_full", (wl, mk, k), "fill1", S)[0]
                mv = res.get("grow_full", (wl, mk, k), "moved", S)[0]
                wr = res.get("grow_full", (wl, mk, k), "written", S)[0]
                ov = res.get("grow_full", (wl, mk, k), "over", S)[0]
                cells.append("%s · %s · %s%s" % (
                    pct(f1), pct(mv), pct(wr),
                    " (%d over)" % round(ov) if ov >= 0.5 else ""))
            w("| %s | %s |" % (name_of(mk), " | ".join(cells)))
        cells = []
        for g in (0.49, 0.99):
            k = round(n0 * g)
            m, h = res.get("grow_full", (wl, "rehash", k), "holds", S)
            mv = res.get("grow_full", (wl, "rehash", k), "moved", S)[0]
            ov = res.get("grow_full", (wl, "rehash", k), "over", S)[0]
            cells.append("+%d LEBs (%.2f×): holds %.2f ±%.2f, moved %s, %d over"
                         % (k, 1 + k / n0, m, h, pct(mv), round(ov)))
        w("\nRehash off its special ratios: " + "; ".join(cells) + ".\n")
        cells = []
        for mk in ("r16-stream-onfull", "r32-stream-onfull"):
            h0 = res.get("grow_full", (wl, mk, ks[0]), "hosted0", S)[0]
            hs = [res.get("grow_full", (wl, mk, k), "hosted1", S)[0]
                  for k in ks]
            mg = [res.get("grow_full", (wl, mk, k), "moved_grow", S)[0]
                  for k in ks]
            cells.append("%s: %s of live ids hosted when full before the grow, "
                         "%s after the refill; moved by the rebalance at the "
                         "grow alone %s" % (name_of(mk), pct(h0),
                                            " / ".join(pct(x) for x in hs),
                                            " / ".join(pct(x) for x in mg)))
        w("Hosted ids (a get reads a second header) and moves at grow time, "
          "+10 / +25 / +50 / +100 %: " + "; ".join(cells) + ".\n")
        mk = "r16-stream-onfull"
        d0 = res.get("grow_full", (wl, mk, ks[0]), "data0", S)[0]
        wg = [res.get("grow_full", (wl, mk, k), "written_grow", S)[0]
              for k in ks]
        rg = [res.get("grow_full", (wl, mk, k), "rewrites_grow", S)[0]
              for k in ks]
        w("The grow itself (its rebalance, before the refill), %s, "
          "+10 / +25 / +50 / +100 %%: written %s of the %.2f MB held; "
          "%s LEB rewrites (commits and room-making).\n"
          % (name_of(mk), " / ".join(pct(x) for x in wg), d0 / 1e6,
             " / ".join("%.0f" % x for x in rg)))
    w("For a rehash, \"over\" counts LEBs an ascending in-place pass overfills")
    w("on the way; for the others, LEBs whose final state does not fit.\n")

    w("## Experiment 2: grow on demand\n")
    w("4 KB blocks, mixed payloads. Formatted at 509 LEBs (a quarter of the")
    w("device); each time the store is full it grows by 25 % of its size, up")
    w("to n_max. **final fill**, and the **mean** fill over every full point.")
    w("**moved**, **written** ÷ final data, over the whole life (moved")
    w("includes the moves of move-on-full). **over**: summed over the grows;")
    w("for a rehash, LEBs the ascending in-place pass overfills on the way")
    w("(as in experiment 1); for the others, LEBs a grow left over capacity")
    w("that were not over before it. **erases per LEB**: LEB rewrites")
    w("(home commits, room-making and forced compactions; copies are")
    w("appends) ÷ final LEBs. **hosted**: share of live ids at the end whose")
    w("LEB is not their home (redirect only).\n")
    w("| mapping | n_max | grows | final fill | mean fill at full | moved | written | over | erases per LEB | hosted |")
    w("|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|")
    for mk in E2_MAPS:
        for n_max in (2038, 1600):
            a = (mk, 509, n_max)
            g = res.get("on_demand", a, "grows", S)[0]
            f, fh = res.get("on_demand", a, "fill", S)
            mf = res.get("on_demand", a, "mean_fill", S)[0]
            mv = res.get("on_demand", a, "moved", S)[0]
            wr = res.get("on_demand", a, "written", S)[0]
            ov = res.get("on_demand", a, "over", S)[0]
            er = res.get("on_demand", a, "erases", S)[0]
            ho = res.get("on_demand", a, "hosted", S)[0]
            w("| %s | %d | %.0f | %s ±%.0f | %s | %.2f | %.2f | %.0f | %.1f | %s |"
              % (name_of(mk), n_max, g, pct(f), 100 * fh, pct(mf), mv, wr,
                 ov, er, pct(ho) if mk.startswith("r") and mk != "rehash"
                 else "-"))

    w("\n## Experiment 3: no resize\n")
    w("Fill until full. 'stream' then rebalances once at the same size and")
    w("fills until full again; move-on-full acts during the fill. Any LEB may")
    w("host a sub-bucket. Cells: fill when full · written ÷ final data.\n")
    w("| workload | id mod n | " +
      " | ".join(name_of(mk) for mk, _ in E3_MAPS[1:]) + " |")
    w("|---|--:|" + "--:|" * (len(E3_MAPS) - 1))
    for wl, (label, _, _, _) in WORKLOADS.items():
        cells = []
        for mk, rb in E3_MAPS:
            f, fh = res.get_nr(wl, mk, rb, "fill1", S)
            wr = res.get_nr(wl, mk, rb, "written", S)[0]
            cells.append("%s ±%.0f" % (pct(f), 100 * fh) if mk == "rehash" else
                         "%s ±%.0f · %.2f" % (pct(f), 100 * fh, wr))
        w("| %s | %s |" % (label, " | ".join(cells)))

    w("\n## Experiment 4: grow, then churn\n")
    w("Fill until full, grow by k LEBs, replace 2× the live set by random")
    w("deletes and fresh inserts, fill until full again. **holds** as in")
    w("experiment 1. **refused**: share of churn inserts refused. **move")
    w("cost**: bytes written by moves during the churn ÷ bytes inserted.\n")
    for wl in ("4kmix", "64kmix"):
        label, n0, cap, _ = WORKLOADS[wl]
        ks = [round(n0 * g) for g in E4_GROWS]
        w("### %s\n" % label)
        w("| mapping | " +
          " | ".join("+%d %%: holds · fill after · refused · move cost"
                     % round(100 * g) for g in E4_GROWS) + " |")
        w("|---|" + "--:|" * len(ks))
        for mk in E4_MAPS:
            cells = []
            for k in ks:
                m, h = res.get("grow_churn", (wl, mk, k), "holds", S)
                f1 = res.get("grow_churn", (wl, mk, k), "fill1", S)[0]
                rf = res.get("grow_churn", (wl, mk, k), "refused", S)[0]
                pc = res.get("grow_churn", (wl, mk, k), "per_ins", S)[0]
                cells.append("%.2f ±%.2f · %s · %.1f %% · %.2f"
                             % (m, h, pct(f1), 100 * rf, pc))
            w("| %s | %s |" % (name_of(mk), " | ".join(cells)))
        w("")

    w("## Experiment 5: a second rebalance right after a grow\n")
    w("Fill until full and grow by k LEBs (the grow rebalances). Then")
    w("rebalance again at the same size, as the restart after a reboot does,")
    w("once with the exact per-LEB projection and once with no per-LEB state,")
    w("and fill each until full. **empty hosted**: share of hosted")
    w("sub-buckets with no live slot when the second pass starts, which a")
    w("pass without per-LEB state cannot see. **holds** as in experiment 1;")
    w("**difference**: no per-LEB state − exact, paired by seed.\n")
    w("| workload | grow | empty hosted | holds, exact | holds, no per-LEB "
      "state | difference |")
    w("|---|--:|--:|--:|--:|--:|")
    for wl in ("4kmix", "64kmix"):
        label, n0, _, _ = WORKLOADS[wl]
        for g in E1_GROWS:
            a = (wl, "r16-stream-onfull", round(n0 * g))
            em = res.get("rebalance_again", a, "empty", S)[0]
            ex, exh = res.get("rebalance_again", a, "exact", S)
            bl, blh = res.get("rebalance_again", a, "blind", S)
            df, dfh = res.get("rebalance_again", a, "diff", S)
            w("| %s | +%d %% | %s | %.2f ±%.2f | %.2f ±%.2f | %+.3f ±%.3f |"
              % (label, round(100 * g), pct(em), ex, exh, bl, blh, df, dfh))
    w("")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true", help="2 seeds")
    ap.add_argument("--seeds", type=int, default=20)
    ap.add_argument("--jobs", type=int, default=None)
    args = ap.parse_args()
    seeds = range(2 if args.quick else args.seeds)
    todo = tasks(seeds)
    rows = {}
    with Pool(args.jobs) as pool:
        for n, ((fn, a), r) in enumerate(pool.imap_unordered(run_task, todo), 1):
            rows[(fn, a)] = r
            if n % 100 == 0:
                print("%d/%d" % (n, len(todo)), file=sys.stderr, flush=True)
    report(Results(rows), seeds)


if __name__ == "__main__":
    main()
