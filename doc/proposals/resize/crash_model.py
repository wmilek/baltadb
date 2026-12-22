#!/usr/bin/env python3
# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0
"""Randomised crash model of sub-bucket redirect, behind
doc/proposals/2026-12-20-volume-resize.md §7 and §8.

NOT project code and not built by CMake. It checks the move protocol and its
rules at the logical level, so the crash-safety claims of the proposal can be
re-run rather than taken on trust.

Model. Every flash primitive (one slot append, one LEB replace) is atomic,
which is what blob_db's slot CRC and its compaction commit (scratch seal, or
ubi_leb_change) give at the logical level. A power cut aborts the running
operation before one of its next few primitives; then the store "mounts"
(slot index reset; half the time a doubt scan refills the index from every
LEB) and ordinary operations carry on. After every operation, get() of every
id and the iterate() set are checked against what was acknowledged.

The store has n0 = 3 homes with q = 2 sub-buckets each, 3 hosts, 24 ids and
LEBs of `cap` slots. Operations: update (index-taught or walk-cursor append),
delete, get, forgetting a LEB in the slot index, moving a random sub-bucket
to a random host or back home, and (in the batch variants) a batch of 2-3
moves to hosts (a move home is never batched) made under one lock with the
home commits deferred to the end of the batch. iterate() is judged by the
ownership rule alone, so a variant's compaction rule shows up as data lost
or brought back, not as an iterate artefact.

Each variant switches one rule of the proposal off or changes one
interaction, to show which failure each rule prevents.

Not modelled: torn bytes inside a primitive, UBI damage and reverts, grow,
shrink, erase_all, large-payload segments, byte sizes (a LEB holds `cap`
slots of any size).

    python3 doc/proposals/resize/crash_model.py --seeds 1000       # narrow
    python3 doc/proposals/resize/crash_model.py --seeds 1000 --cap 10 \\
            --cut-window 8 --no-enospc-reset                       # wide
    python3 doc/proposals/resize/crash_model.py -v no_step1        # traces

The rare failures (index_over_every_LEB+clock fails 2 seeds in 1 000 in the
narrow configuration) need about 1 000 seeds to show; with fewer seeds such
a variant can report no violation, which is flagged UNEXPECTED.

Pure Python, standard library only.
"""

import argparse
import random
import sys


class Crash(Exception):
    pass


class Bad(Exception):
    pass


class Store:
    def __init__(self, v, cap=6, hosts=3, n0=3, q=2, ids=24):
        self.v = v
        self.n0, self.q, self.cap = n0, q, cap
        self.n_store = n0 + hosts
        self.leb = [dict(valid=False, table=None, slots=[])
                    for _ in range(self.n_store)]
        self.truth = {}
        self.ids = list(range(1, ids + 1))
        self.prims = 0
        self.crash_at = None
        self.pending = {}  # batch: id -> LEB holding its uncommitted copy
        self.sidx_reset()

    # ---- primitives ---------------------------------------------------------
    def prim(self):
        self.prims += 1
        if self.crash_at is not None and self.prims >= self.crash_at:
            self.crash_at = None
            raise Crash()

    def p_append(self, L, slot):
        self.prim()
        self.leb[L]['slots'].append(slot)
        self.sidx_note(L, slot[0], len(self.leb[L]['slots']) - 1,
                       slot[1] == 'T')

    def p_replace(self, L, table, slots):
        self.prim()
        self.leb[L] = dict(valid=True, table=table, slots=list(slots))
        self.sidx_rebuild(L)

    # ---- mapping ------------------------------------------------------------
    def hu(self, i):
        return i % self.n0, (i // self.n0) % self.q

    def table(self, h):
        e = self.leb[h]
        return e['table'] if e['valid'] and e['table'] else None

    def loc(self, i):
        h, u = self.hu(i)
        t = self.table(h)
        return t[u] if t and t[u] is not None else h

    def owned(self, L, i):
        """The ownership rule: a slot of i counts only in loc(i)."""
        return self.loc(i) == L

    # ---- slot index (blob_db_slot_index.c semantics) --------------------------
    # sidx: None (off), 'homes' (the N0 homes, cells for any id),
    # 'homes_strict' (the N0 homes, cells only for ids at their home: the
    # proposal), 'all_mod_nstore' / 'all_mod_home' (every LEB on, cell keyed
    # by id % n_store or id % n0, as today's bucket_of()).
    def sidx_reset(self):
        sidx = self.v.get('sidx')
        if sidx in ('homes', 'homes_strict'):
            self.g_n = self.n0
        elif sidx in ('all_mod_nstore', 'all_mod_home'):
            self.g_n = self.n_store
        else:
            self.g_n = 0
        self.cells = {}
        self.cursor = {}   # LEB -> 0 unknown, else slots in the log + 1

    def bucket_of(self, i):
        if self.v.get('sidx') == 'all_mod_home':
            return i % self.n0
        return i % self.g_n

    def on(self, L):
        return self.g_n and L < self.g_n

    def sidx_forget(self, L):
        if not self.on(L):
            return
        self.cursor[L] = 0
        for i in list(self.cells):
            if self.bucket_of(i) == L:
                del self.cells[i]

    def strict_skip(self, L, i):
        return self.v.get('sidx') == 'homes_strict' and i % self.n0 != L

    def sidx_note(self, L, i, off, tomb):
        if not self.on(L) or not self.cursor.get(L):
            return
        if off != self.cursor[L] - 1:
            self.sidx_forget(L)
            return
        self.cursor[L] = off + 2
        if self.strict_skip(L, i):
            return
        if tomb:
            self.cells.pop(i, None)
        elif not self.v.get('clock') or i in self.cells:
            # CLOCK: note() only refreshes a cell that exists
            self.cells[i] = off

    def sidx_rebuild(self, L):
        if not self.on(L):
            return
        self.sidx_forget(L)
        self.cursor[L] = 1
        for off, s in enumerate(self.leb[L]['slots']):
            self.sidx_note(L, s[0], off, s[1] == 'T')

    def sidx_learn(self, L, i, off):
        if not self.on(L):
            return
        cur = len(self.leb[L]['slots']) + 1
        if not self.cursor.get(L):
            self.cursor[L] = cur
        elif self.cursor[L] != cur:
            self.sidx_forget(L)
            return
        if off is not None and not self.strict_skip(L, i):
            self.cells[i] = off

    # ---- reads --------------------------------------------------------------
    def value_at(self, L, idx, i, depth=0):
        s = self.leb[L]['slots'][idx]
        if s[0] != i or depth > 8:
            raise Bad('unreadable (delta chain)')
        if s[1] == 'F':
            return s[2]
        if s[1] == 'D':
            prev, d = s[2]
            if prev >= idx:
                raise Bad('unreadable (delta chain)')
            ps = self.leb[L]['slots'][prev]
            if ps[0] != i or ps[1] == 'T':
                raise Bad('unreadable (delta base is not a slot of this id)')
            return self.value_at(L, prev, i, depth + 1) + d
        return None

    def latest_idx(self, L, i):
        last = None
        for k, s in enumerate(self.leb[L]['slots']):
            if s[0] == i:
                last = k
        return last

    def get_at(self, L, i, use_index=True, learn=True):
        if not self.leb[L]['valid']:
            return None, None
        if use_index and self.on(L) and self.cursor.get(L) and \
                i in self.cells:
            off = self.cells[i]
            sl = self.leb[L]['slots']
            if off < self.cursor[L] - 1 and off < len(sl) and sl[off][0] == i:
                return (None if sl[off][1] == 'T'
                        else self.value_at(L, off, i)), off
            if learn:
                self.sidx_forget(L)
        k = self.latest_idx(L, i)
        if learn:
            self.sidx_learn(L, i, k)
        if k is None:
            return None, None
        s = self.leb[L]['slots'][k]
        return (None if s[1] == 'T' else self.value_at(L, k, i)), k

    def cell_at_home(self, i):
        """The offset of a valid index cell of i at its home, or None."""
        h = i % self.n0
        if self.on(h) and self.cursor.get(h) and i in self.cells:
            off = self.cells[i]
            sl = self.leb[h]['slots']
            if off < self.cursor[h] - 1 and off < len(sl) and sl[off][0] == i:
                return off
        return None

    def get(self, i, learn=True):
        if self.v.get('fastpath'):
            # an index hit at the home skips reading the home's table
            off = self.cell_at_home(i)
            if off is not None:
                h = i % self.n0
                sl = self.leb[h]['slots']
                return None if sl[off][1] == 'T' \
                    else self.value_at(h, off, i)
        return self.get_at(self.loc(i), i, learn=learn)[0]

    def wloc(self, i):
        """Where a write of i goes. 'fastpath': an index cell at the home
        stands for the table (the id is at home). 'cursor_shortcut': a known
        index cursor of the home stands for its header, as
        read_bucket_hdr()/bucket_cursor() let it today, so the table is
        never read."""
        h = i % self.n0
        if self.v.get('cursor_shortcut') and self.on(h) and self.cursor.get(h):
            return h
        if self.v.get('fastpath') and self.cell_at_home(i) is not None:
            return h
        return self.loc(i)

    def keeps(self, L, i):
        """What a compaction of L keeps (before 'newest slot, no tombstone')."""
        if self.v.get('batch') == 'keep' and self.pending.get(i) == L:
            return True                      # an uncommitted copy of a batch
        rule = self.v.get('home_rule')
        if rule is None or L >= self.n0:
            return self.owned(L, i)          # the generic rule
        own_home = i % self.n0 == L
        if rule == 'own_only':               # drop every foreign id
            return own_home and self.owned(L, i)
        return self.owned(L, i) if own_home else True   # 'keep_foreign'

    def live_image(self, L, keep=lambda i: False):
        """Compaction's image: kept ids, newest slot, materialised, no
        tombstones."""
        out, seen = [], set()
        sl = self.leb[L]['slots']
        for k in range(len(sl) - 1, -1, -1):
            i = sl[k][0]
            if i in seen:
                continue
            seen.add(i)
            if not (self.keeps(L, i) or keep(i)):
                continue
            if sl[k][1] == 'T':
                continue
            out.append((i, 'F', self.value_at(L, k, i)))
        out.reverse()
        return out

    # ---- writes ---------------------------------------------------------------
    def ensure(self, L):
        if not self.leb[L]['valid']:
            self.p_replace(L, None, [])

    def compact(self, L, keep=lambda i: False):
        self.p_replace(L, self.leb[L]['table'], self.live_image(L, keep))

    def room(self, L, keep=lambda i: False):
        self.ensure(L)
        if len(self.leb[L]['slots']) >= self.cap:
            self.compact(L, keep)
        return len(self.leb[L]['slots']) < self.cap

    def update(self, i, val):
        L = self.wloc(i)
        self.ensure(L)
        cur, k = self.get_at(L, i)
        if self.v.get('delta') and cur is not None and \
                len(self.leb[L]['slots']) < self.cap:
            self.p_append(L, (i, 'D', (k, val - cur)))
        else:
            if not self.room(L):
                raise Bad('ENOSPC')
            self.p_append(L, (i, 'F', val))
        self.truth[i] = val

    def update_walk(self, i, val):
        """An append whose cursor comes from a walk that does not teach the
        index (index_commit(), seg_write_chunk(), seg_release_one())."""
        L = self.wloc(i)
        self.ensure(L)
        if not self.room(L):
            raise Bad('ENOSPC')
        self.p_append(L, (i, 'F', val))
        self.truth[i] = val

    def delete(self, i):
        L = self.wloc(i)
        cur, _ = self.get_at(L, i)
        if cur is None:
            return
        if not self.room(L):
            raise Bad('ENOSPC')
        self.p_append(L, (i, 'T', None))
        self.truth.pop(i, None)

    # ---- the move (proposal §7.4) ---------------------------------------------
    def sub_ids(self, h, u):
        return [i for i in self.ids if self.hu(i) == (h, u)]

    def move(self, h, u, B):
        ids = self.sub_ids(h, u)
        A = self.loc(ids[0])
        if A == B:
            return
        t = list(self.table(h) or [None] * self.q)
        insub = set(ids)
        # the newest version of each live id, as get() sees it, materialised
        copies = []
        for i in ids:
            val, k = self.get_at(A, i, use_index=False)
            if val is None:
                continue
            if self.v.get('verbatim_delta') and \
                    self.leb[A]['slots'][k][1] == 'D':
                copies.append((i, 'D', self.leb[A]['slots'][k][2]))
            else:
                copies.append((i, 'F', val))
        if B != h:
            # step 1: B must hold no slot of (h, u)
            if not self.v.get('no_step1'):
                self.ensure(B)
                if any(s[0] in insub for s in self.leb[B]['slots']):
                    self.compact(B)
            # step 2: copies, unowned until the commit
            for c in copies:
                if not self.room(B, keep=lambda i: i in insub):
                    raise Bad('ENOSPC in move')
                self.p_append(B, c)
            t[u] = B
        else:
            if self.v.get('home_provisional'):
                for c in copies:
                    if not self.room(h, keep=lambda i: i in insub):
                        raise Bad('ENOSPC in move')
                    self.p_append(h, c)
            t[u] = None
        # step 3, the commit: rewrite h with the new table. h's own slots are
        # judged under the OLD table; moving home adds the copies here.
        newt = t if any(x is not None for x in t) else None
        img = self.live_image(h) if self.leb[h]['valid'] else []
        img = [s for s in img if s[0] not in insub]
        if B == h:
            img += copies
        self.p_replace(h, newt, img)

    def batch(self, moves):
        """Moves to hosts (never home) under one lock, home commits deferred to
        the end: steps 1 and 2 of every move, then one rewrite per home.
        batch='keep': every compaction keeps the uncommitted copies (the
        pending (h, u) -> B set held in RAM); 'drop': it does not."""
        staged = {}
        try:
            for (h, u), B in moves:
                ids = self.sub_ids(h, u)
                A = self.loc(ids[0])
                if A == B or B == h:
                    continue
                insub = set(ids)
                copies = []
                for i in ids:
                    val, k = self.get_at(A, i, use_index=False)
                    if val is not None:
                        copies.append((i, 'F', val))
                self.ensure(B)
                if any(s[0] in insub for s in self.leb[B]['slots']):
                    self.compact(B)
                for c in copies:
                    if not self.room(B, keep=lambda i: i in insub):
                        raise Bad('ENOSPC in move')
                    self.p_append(B, c)
                    self.pending[c[0]] = B
                staged.setdefault(h, []).append((u, B, insub))
            for h, lst in staged.items():
                t = list(self.table(h) or [None] * self.q)
                gone = set()
                for u, B, insub in lst:
                    t[u] = B
                    gone |= insub
                newt = t if any(x is not None for x in t) else None
                img = self.live_image(h) if self.leb[h]['valid'] else []
                img = [s for s in img if s[0] not in gone]
                self.p_replace(h, newt, img)
                for i in gone:
                    self.pending.pop(i, None)
        finally:
            self.pending = {}

    # ---- checks ---------------------------------------------------------------
    def iterate(self):
        """Every live id once: the newest slot of each id in each LEB,
        counted only where the ownership rule puts it. It is judged by
        ownership alone, never by a variant's compaction rule, so the
        home_rule variants are caught by what their compactions lose or
        bring back, not by iterate."""
        out = {}
        for L in range(self.n_store):
            if not self.leb[L]['valid']:
                continue
            sl = self.leb[L]['slots']
            seen = set()
            for k in range(len(sl) - 1, -1, -1):
                i = sl[k][0]
                if i in seen:
                    continue
                seen.add(i)
                if not self.owned(L, i) or sl[k][1] == 'T':
                    continue
                if i in out:
                    raise Bad('iterate: id %d twice' % i)
                out[i] = self.value_at(L, k, i)
        return out

    def check(self, what):
        for i in self.ids:
            try:
                g = self.get(i, learn=False)
            except Bad as e:
                raise Bad('%s: get(%d): %s' % (what, i, e))
            if g != self.truth.get(i):
                raise Bad('%s: get(%d) = %r, acknowledged %r' %
                          (what, i, g, self.truth.get(i)))
        it = self.iterate()
        if it != self.truth:
            raise Bad('%s: iterate %r != acknowledged %r' %
                      (what, it, self.truth))


def run(v, seed, args, steps=400):
    """Returns (ok, ops done, message, log, stats)."""
    rng = random.Random(seed)
    s = Store(v, cap=args.cap, hosts=args.hosts)
    hosts = list(range(s.n0, s.n_store))
    log = []
    nextval = 100
    st = dict(ops=0, armed=0, cut=0, updates=0, enospc=0)
    for _ in range(steps):
        r = rng.random()
        st['ops'] += 1
        if rng.random() < 0.15:
            s.crash_at = s.prims + 1 + rng.randrange(args.cut_window)
            st['armed'] += 1
        st['updates'] += r < 0.40
        try:
            if r < 0.30:
                i = rng.choice(s.ids)
                nextval += 1
                log.append(('update', i, nextval))
                s.update(i, nextval)
            elif r < 0.40:
                i = rng.choice(s.ids)
                nextval += 1
                log.append(('update_walk', i, nextval))
                s.update_walk(i, nextval)
            elif r < 0.50:
                i = rng.choice(s.ids)
                log.append(('delete', i))
                s.delete(i)
            elif r < 0.60:
                i = rng.choice(s.ids)
                log.append(('get', i))
                s.get(i)
            elif r < 0.65:
                L = rng.randrange(s.n_store)
                log.append(('index_forget', L))
                s.sidx_forget(L)
            elif v.get('batch') and rng.random() < 0.5:
                subs = rng.sample([(h, u) for h in range(s.n0)
                                   for u in range(s.q)], rng.choice((2, 3)))
                pool = list(range(s.n_store)) if v.get('homes_host') else hosts
                one = rng.choice(pool) if rng.random() < 0.5 else None
                moves = [((h, u), one if one is not None else rng.choice(pool))
                         for h, u in subs]
                log.append(('batch', moves))
                s.batch(moves)
            else:
                h = rng.randrange(s.n0)
                u = rng.randrange(s.q)
                B = rng.choice(list(range(s.n_store)) if v.get('homes_host')
                               else hosts + [h])
                log.append(('move', (h, u), B))
                s.move(h, u, B)
        except Crash:
            st['cut'] += 1
            doubt = rng.random() < 0.5
            log.append(('CUT', 'mount with doubt scan' if doubt else 'mount'))
            s.crash_at = None
            s.sidx_reset()
            if doubt:   # scan_bucket(): note every slot of every LEB
                for L in range(s.n_store):
                    if s.leb[L]['valid'] and s.on(L):
                        s.sidx_forget(L)
                        s.cursor[L] = 1
                        for off, sl in enumerate(s.leb[L]['slots']):
                            s.sidx_note(L, sl[0], off, sl[1] == 'T')
        except Bad as e:
            if 'ENOSPC' not in str(e):
                return False, len(log), str(e), log, st
            log.append(('ENOSPC',))
            st['enospc'] += r < 0.40
            s.crash_at = None
            if not args.no_enospc_reset:
                s.sidx_reset()
            continue
        s.crash_at = None
        try:
            s.check('after %s' % (log[-1],))
        except Bad as e:
            return False, len(log), str(e), log, st
    return True, len(log), '', log, st


# Variants. 'expect' says what the proposal claims: no violation for its own
# rules, a failure for each rule switched off.
VARIANTS = {
    # the proposal's rules
    'proposed':                      (dict(), 'none'),
    'proposed+delta':                (dict(delta=True), 'none'),
    'proposed+delta+index_strict':   (dict(delta=True, sidx='homes_strict'),
                                      'none'),
    'proposed+delta+index_strict+fastpath':
        (dict(delta=True, sidx='homes_strict', fastpath=True), 'none'),
    'homes_as_hosts':                (dict(homes_host=True), 'none'),
    'homes_as_hosts+delta+index_strict':
        (dict(homes_host=True, delta=True, sidx='homes_strict'), 'none'),
    # one rule off
    'no_step1':                      (dict(no_step1=True), 'fail'),
    'verbatim_delta_copies':         (dict(delta=True, verbatim_delta=True),
                                      'fail'),
    'index_over_every_LEB':          (dict(sidx='all_mod_nstore'), 'fail'),
    'index_over_every_LEB+clock':    (dict(sidx='all_mod_nstore', clock=True),
                                      'fail'),
    'index_keyed_by_home':           (dict(sidx='all_mod_home'), 'fail'),
    'homes_as_hosts+index_not_strict':
        (dict(homes_host=True, sidx='homes'), 'fail'),
    'move_home_by_appends':
        (dict(delta=True, sidx='homes_strict', fastpath=True,
              home_provisional=True), 'fail'),
    'homes_as_hosts+home_keeps_own_only':
        (dict(homes_host=True, home_rule='own_only'), 'fail'),
    'homes_as_hosts+home_keeps_foreign':
        (dict(homes_host=True, home_rule='keep_foreign'), 'fail'),
    # deferred commits (a batch of moves under one lock)
    'batch+keep_pending':            (dict(batch='keep'), 'none'),
    'batch+keep_pending+homes_as_hosts+delta+index_strict+fastpath':
        (dict(batch='keep', homes_host=True, delta=True, sidx='homes_strict',
              fastpath=True), 'none'),
    'batch_without_keep_pending':    (dict(batch='drop'), 'fail'),
    # the index cursor stands for the home header on the write path
    'index_cursor_skips_table':
        (dict(sidx='homes_strict', cursor_shortcut=True), 'fail'),
}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('variants', nargs='*', help='default: all')
    ap.add_argument('--seeds', type=int, default=300)
    ap.add_argument('--cap', type=int, default=6, help='slots per LEB')
    ap.add_argument('--hosts', type=int, default=3)
    ap.add_argument('--cut-window', type=int, default=4,
                    help='a cut lands before one of the next N primitives')
    ap.add_argument('--no-enospc-reset', action='store_true',
                    help='an ENOSPC does not reset the slot index')
    ap.add_argument('-v', action='store_true', help='print the shortest trace')
    args = ap.parse_args()
    unknown = [n for n in args.variants if n not in VARIANTS]
    if unknown:
        ap.error('unknown variant(s): %s' % ', '.join(unknown))
    print('seeds %d, cap %d, hosts %d, cut window %d, ENOSPC %s the index'
          % (args.seeds, args.cap, args.hosts, args.cut_window,
             'keeps' if args.no_enospc_reset else 'resets'))
    surprises = 0
    tot = dict(ops=0, armed=0, cut=0, updates=0, enospc=0)
    for name, (v, expect) in VARIANTS.items():
        if args.variants and name not in args.variants:
            continue
        fails = []
        for seed in range(args.seeds):
            ok, step, msg, log, st = run(v, seed, args)
            if not ok:
                fails.append((step, seed, msg, log))
            elif expect == 'none':
                for k in tot:
                    tot[k] += st[k]
        if not fails:
            line = 'no violation'
            bad = expect == 'fail'
        else:
            step, seed, msg, log = min(fails)
            line = '%d/%d fail; shortest: seed %d, %s' % (
                len(fails), args.seeds, seed, msg)
            bad = expect == 'none'
        surprises += bad
        print('%-42s expect %-4s  %s%s' % (name, expect, line,
                                           '  UNEXPECTED' if bad else ''))
        if fails and args.v:
            for e in log[-12:]:
                print('        ', e)
        sys.stdout.flush()
    if tot['ops']:
        print('proposed-rule variants: a cut armed on '
              '%.1f %% of operations, fired on %.1f %%; %.1f %% of updates '
              'ended in -ENOSPC' % (100 * tot['armed'] / tot['ops'],
                                    100 * tot['cut'] / tot['ops'],
                                    100 * tot['enospc'] / max(1, tot['updates'])))
    if surprises:
        print('%d UNEXPECTED result(s); a rare failure (e.g. '
              'index_over_every_LEB+clock, 2/1000) needs about 1 000 seeds'
              % surprises)
    return 1 if surprises else 0


if __name__ == '__main__':
    sys.exit(main())
