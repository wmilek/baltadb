# Implementation design — `seq` sparse indexed array (L2)

Status: **implemented** (format v2) — `lib/containers/seq/seq.c`, tested by
`tests/lib/containers/seq`. Normative contract: `doc/layers/l2_containers.md`
§4.1 and `include/app/lib/containers/shape_seq.h`. Upper layers depend only on
that contract, never on the layout below (P6).

---

## 1. Shape

A fixed-capacity array of slots. A slot is empty, holds a small element
inline, or names a blob holding a larger one — kvhash's spill-out
(`doc/proposals/2026-10-09-kvhash-spill.md`) applied to an array. The slots
live in one array inside the root, or in leaves named by the root, chosen at
create from `seq_config.max_elems` and fixed thereafter.

## 2. On-flash layout (v2)

```
root   [u32 magic 'CSEQ'] [u8 version = 2] [u8 depth] [u8 slot_bytes = 8]
       [u8 leaf_slots] [u32 capacity] [u32 len]                         16 B
  depth 1: then one array, for the whole capacity
  depth 2: then [u64 leaf]*ceil(capacity / leaf_slots), each a leaf id or 0
leaf   one array, for leaf_slots indexes
array  [u64 pend] [slot]*k     k up to the last non-empty slot; the rest
                               are not stored and read as empty
slot   8 bytes, byte 7 is a tag:
  all zero            empty
  tag & 0x80 (INL)    inline element: tag & 0x3f bytes at slot[0..]
    tag & 0x40 (PEND) ... unless the array's pend id resolves: then that
                      blob is the element (§5)
  otherwise           spilled: the slot is the element's u64 blob id
```

Integers are host order, as in blob_db and kvhash; the tag being the top byte
of a spilled id assumes a little-endian CPU (`BUILD_ASSERT`) and an id below
2⁶³ (blob_db ids count up from 2; a spill that would get a larger one answers
`-ENOSPC`). `leaf_slots` is 0 at depth 1. Once `destroy` has committed, the
magic reads `'CSQD'` (§6).

A slot is **occupied** when it is below `len` and does not read empty. A
spilled id that does not resolve (reserved but never bound, or deleted) reads
empty; so does a leaf id that does not resolve, for all its slots. Slots at
or past `len` read empty whatever they hold.

Anything that is not a well-formed root or leaf — wrong magic, version or
slot size, a depth other than 1 or 2, a capacity past what two levels hold,
a length that does not match the geometry, `len` past the capacity, an
inline length over 7, a pend id with no slot waiting for it or a flagged slot
with no pend id — is `-EIO`, never a read outside the slot or the root.

## 3. Capacity and space

| payload cap | one level | two levels |
|---|---|---|
| 256 B (default) | 29 | 30 × 31 = 930 |
| 2016 B (`BLOB_DB_LARGE_PAYLOADS` default) | 249 | 250 × 251 = 62 750 |

`max_elems` 0 means one full level. Past two levels `create` answers
`-EINVAL` and writes nothing. Leaves hold at most 255 slots (`leaf_slots` is a
byte).

An element of up to `BLOB_CONTAINER_SEQ_INLINE_MAX` bytes (default and
maximum 7) is stored in its slot. A larger one is spilled; its size limit is
blob_db's — one payload, or `BLOB_DB_MAX_OBJECT_LEN` with large payloads on.
930 elements of up to 7 bytes take 31 blobs (root and 30 leaves, about 8 KB);
format v1, which gave every element its own blob, took 930 blobs and about
26–30 KB.

A spilled slot stays spilled: writing a small element there rewrites its blob
rather than freeing it, so that a replace is always one write. `del` and
`truncate` free it.

## 4. Cost

Measured by the crash suite's write counter (two levels; at one level the
array is the root, which saves a read and sometimes a write).

| op | reads | writes |
|---|---|---|
| `get` | root + leaf (+ element if spilled) | 0 |
| `len`, `stat` | root | 0 |
| `set`, spilled slot | root + leaf + size probe | **1** — the element, in place |
| `set`, small element below `len` | root + leaf | **1** — the leaf |
| `set`, large element into an empty slot below `len` | root + leaf | 2 — leaf, element |
| `set`, large element over a small one | root + leaf | 3 — leaf (pend), element, leaf |
| `set`/`append` at or past `len` | root + leaf, + each array between `len` and the index | as above, then root (`len`); +1 (root) when the leaf is new. Depth 1, small element: **1** |
| `del` | root + leaf | 1 small (leaf); 2 spilled (element delete, leaf) |
| `truncate`, shrinking | root + each array in the range | root, then one delete per spilled element and one write or delete per leaf, then root if it changed |
| `truncate`, growing | root + each array in the range | 1 — root |
| `next` | root + each array scanned + one read per spilled element | 0 |
| `destroy` | root + every leaf | root (mark), one delete per spilled element and leaf, root delete |

The cost of inline storage is wear: a small element's write rewrites its
array (up to one payload) where a spilled one writes only itself.
`BLOB_CONTAINER_SEQ_INLINE_MAX=0` spills everything, for applications that
replace elements far more often than they add them.

## 5. Mutation order and crash analysis

`seq` does not use the generic stage/prepare/commit/cleanup/clear protocol of
`l2_containers.md` §2.2; per that section's last paragraph, this is its own
crash analysis against P7. Every mutation has one commit and needs no intent
blob, because blob_db reserves ids without writing (`alloc_id` → bind), a
reserved id is never issued again even across a crash, and an unbound or
deleted id reads `-ENOENT`. An id is therefore written into its parent
**before** it is bound, and deleted **before** its parent forgets it, so every
blob is named from the moment it exists until it is gone.

| op | order | commit | residue of a crash |
|---|---|---|---|
| `set`, spilled slot that resolves | update the element | that update | none |
| `set`, small element | write the array | that write | none |
| `set`, large element into an empty slot | `alloc_id`; write the array naming it; bind | the bind | a slot naming an unbound id — reads empty |
| `set`, large element over a small one | `alloc_id`; write the array with it as `pend` and the slot flagged PEND; bind; write the array moving the id into the slot | the bind | before it: an unbound pend id — the inline bytes still read; after it: a pend id that resolves — the new element reads. Settled (§5.1) |
| new leaf (any `set` into it) | `alloc_id`; root write naming it; then the leaf's first write binds it | as the `set` | a root naming an unbound leaf — all slots read empty |
| `set`/`append` at or past `len` | release `[len, index)` (§5.2); as above; root write of the new `len` (depth 1, small element: slot and `len` in one root write) | the root write | the element bound past `len` — invisible, reused by the next `set` there |
| `del`, small | write the array | that write | none |
| `del`, spilled | delete the element; write the array clearing the slot | the delete | a slot naming a deleted id — reads empty |
| `truncate`, shrinking | root write of the new `len`; release `[len, capacity)` (§5.2); root write of the cleared slots or leaves | the first root write | elements past `len`, still named — invisible (§5.2) |
| `truncate`, growing | release `[len, new_len)`; root write of the new `len` | that write | none |

The generic protocol says a dangling reference is impossible and, if seen, an
anomaly to repair. Here it is deliberate: a slot names an id *before* the id
is bound, and an element is deleted *before* its slot is cleared, so a slot
whose id does not resolve is the ordinary encoding of "empty". That is still
P7 — a reference that does not resolve is absent.

**`set` binds only an id it has just reserved, or one that resolves.** A slot
whose id answers `-ENOENT` gets a fresh `alloc_id`, because the sequence
cannot tell an id reserved but never bound from a deleted one, and binding a
deleted id is undefined (L1 D3). The same holds for leaves.

### 5.1 Pend

Replacing a small element with a large one changes the slot from bytes to an
id. Writing the id over the bytes before binding would make the slot read
empty until the bind; binding first would leave a blob nothing names. So the
array carries one spare id, `pend`: the array is written with the new id
there and the slot flagged, readers keep reading the inline bytes until the
id resolves and the blob from then on, and a last write moves the id into
the slot. Every mutation that loads an array first **settles** a leftover
pend — the slot takes the id if it resolves, else the flag and the id are
dropped — and writes the settled array before anything else.

### 5.2 Residue past `len`

Two things leave elements past `len`: a fill at or past `len` cut before its
root write, and a shrink cut after its commit. Both are invisible, still
named from the root, and released by:

- **the gap rule** — before `len` is raised over slots (`set` further out, a
  growing `truncate`), their elements are released, so residue never becomes
  visible as data nobody wrote; a `set` at the residue's own index reuses it;
- **a repeat `truncate`**, at any length, which releases everything at or
  past it;
- **`destroy`**, which releases everything the root reaches.

So an interrupted shrink is finished by the caller repeating it, as
`shape_seq.h` documents for `-EIO`, not by an unrelated mutation (format v1
kept a mark in the root for that; v2 drops it to save the code). For the
same reason a shrink whose release fails with `-ENOSPC` after the commit
answers `-EIO`: the length has changed, and `-ENOSPC` promises it has not.

### 5.3 Testing

The crash suite (`tests/lib/containers/seq/src/crash.c`) cuts power after
every write of 32 mutations — every inline/spilled transition, holes, appends
opening leaves, sets past `len`, `del` of both kinds, truncate shrink, to 0
and grow, at both depths — and, after each cut, again after every write of a
follow-up `set` (small, and large over a small slot, which settles a pend).
It also cuts a repeat `truncate` at every point, and `destroy`. After every
cut and remount the sequence must be wholly old or wholly new, progress
monotonic, a retry must succeed, and `destroy` must bring `blob_db_count()`
back to exactly where it was before the sequence was created.

## 6. Destroy

Destroy (`l2_containers.md` §2.4) rewrites the root with magic `'CSQD'` —
every op answers `-ENOENT` from then on — then releases every element the
root reaches, past `len` too so residue goes with it, each leaf after its
elements, and the root last. `-ENOENT` from any delete counts as done, and a
leaf that keeps an element it failed to release is kept too, so a repeat
resumes where the last attempt stopped. Past the mark, `-ENOSPC` is answered
as `-EIO` (part-way released, repeat), since the sequence is no longer
untouched.

## 7. Code shared with kvhash

`lib/containers/common/container_part.h`: the byte accessors, the write hooks
(`cpart_update`/`cpart_delete` — `blob_db_update`/`blob_db_delete` inlined in
production, one shared power-cut counter in test builds), `cpart_release`
(delete, `-ENOENT` counts as done) and `cpart_read` (read a spilled part, or
probe its length). kvhash's packed bucket entries and its spill write order
are **not** shared: an array of fixed slots needs no entry list, and kvhash
binds a new spill blob before its bucket names it, which seq's
no-unnamed-blob rule does not allow.

Cortex-M33, `-Os`: seq 2898 B of code (v1: 3245 B), kvhash 5216 B (5390 B
before sharing), shared helpers 114 B.

## 8. Invariant checklist (`l2_containers.md` §5)

1. Single-integer reachability — every element and leaf is named from the root.
2. Typed root — `'CSEQ'` magic, version and slot size.
3. One commit point per mutation — §5.
4. O(1) RAM — no handle state; every op starts from the root.
5. Bounded stack — a few locals; no recursion.
6. Shared working memory — the root and one leaf are held in the two
   buffers all L2 containers share; seq has no buffer of its own.
7. Resumable destruction — §6.

## 9. Open items

- **Root ids as elements.** An 8-byte element (another container's root id)
  is one byte too long to inline, so arrays of roots still spill every
  element. A fixed-size-element variant (a bitmap plus 8 bytes per slot)
  would hold 930 of them in about 8 KB; it changes the shape, so it waits for
  a use case.

## 10. History

Until 2026-11 `seq` was specified as a byte stream — a chain of chunk nodes
behind `len/read/append/truncate` on bytes — meant for file bodies. L1
decision D4 (amended; proposal D10) moved large values into L1 itself, with
O(1) seek and pread/pwrite, and blobfs bodies are L1 blobs, so that role is
gone. The shape was redefined around what L1 cannot do: many separately
replaced values under one root.

Format v1 (2026-12, never released) gave every element its own blob and kept
a trim mark in a 24-byte root header. v2 stores small elements inline, adds
the pend word, drops the trim mark, and shares its helpers with kvhash: about
3× less flash for small elements and 350 B less code.
