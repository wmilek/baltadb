# Implementation design — `seq` sparse indexed array (L2)

Status: **implemented** — `lib/containers/seq/seq.c`, tested by
`tests/lib/containers/seq`. Normative contract: `doc/layers/l2_containers.md`
§4.1 and `include/app/lib/containers/shape_seq.h`. Upper layers depend only on
that contract, never on the layout below (P6).

---

## 1. Shape

A fixed-capacity array of slots; each occupied slot names one element blob.
One or two levels of id arrays, like the `kvhash` directory
(`l2_containers.md` §4.3), and like it the geometry is derived at create from
`seq_config.max_elems` and fixed thereafter: one level when the capacity fits
in the root, two otherwise.

## 2. On-flash layout (v1)

```
root     [u32 magic 'CSEQ'] [u8 version = 1] [u8 depth] [u16 leaf_slots]
         [u32 capacity] [u32 len] [u32 trim_from] [u32 reserved]      24 B
         [u64 child]*n
  depth 1: n = capacity;                       child[i] is slot i, or 0
  depth 2: n = ceil(capacity / leaf_slots);    child[j] is a leaf, or 0
leaf     [u64 slot_id]*leaf_slots              created on first use
element  the caller's bytes, verbatim          one blob per element
```

All integers are host order, as in `kvhash` and blob_db. `leaf_slots` is 0 at
depth 1 and `MAX_PAYLOAD / 8` at depth 2; it is stored so that a build with a
different payload cap still reads the leaves correctly (or refuses with `-EIO`
when its buffer cannot hold them). `trim_from` is `0xffffffff` when no
truncate is pending (§5). Once `destroy` has committed, the magic reads
`'CSQD'` instead (§6).

A slot is **occupied** when it is below `len` and its id resolves; id 0, an
id reserved but never bound, and a deleted id all read as **empty**. A leaf id
that does not resolve is a leaf of empty slots. Slots at or past `len` read as
empty whatever they hold.

Anything that is not a well-formed root — wrong magic or version, a depth
other than 1 or 2, a length that does not match the geometry, `len` past the
capacity — is `-EIO`.

## 3. Capacity

| payload cap | one level | two levels |
|---|---|---|
| 256 B (default) | 29 | 29 × 32 = 928 |
| 2016 B (`BLOB_DB_LARGE_PAYLOADS` default) | 249 | 249 × 252 = 62 748 |

`max_elems` 0 means one full level. Past two levels, `create` answers `-EINVAL`
and writes nothing. An element is its own blob, so its size limit is
blob_db's: one payload, or `BLOB_DB_MAX_OBJECT_LEN` with large payloads on, in
which case an element can itself be segmented.

## 4. Cost

Depth 2, measured by the crash suite's write counter; depth 1 saves the leaf
read and the leaf write.

| op | reads | writes |
|---|---|---|
| `get` | root + leaf + element | 0 |
| `len`, `stat` | root | 0 |
| `set`, slot occupied | root + leaf + size probe | **1** — the element, updated in place, id kept |
| `set`, empty slot below `len` | root + leaf | 2 — leaf, element |
| `set`/`append` at or past `len` | root + leaf (+ each leaf between `len` and the index) | 3 — leaf, element, root; 4 when the slot's leaf is new (root, leaf, element, root) |
| `del` | root + leaf | 2 — element delete, leaf |
| `truncate`, shrinking | root + each leaf in the range | root, then one delete per element and one write or delete per leaf, then root |
| `truncate`, growing | root + each leaf in the range | 1 — root |
| `next` | root + each leaf scanned + one probe per non-zero slot (+ element if asked) | 0 |
| `destroy` | root + every leaf | root (mark), one delete per element and per leaf, root delete |

At depth 1 the root is the id array, so a fill at or past `len` writes it
twice — once naming the reserved id, once with the new `len` — and costs 3
writes; a fill below `len` costs 2 (root, element).

Replacing an element is the common case for slot tables and costs one write
with no stage: the element blob belongs to the sequence alone, so it is
rewritten in place (`l1_model_container.md` §3.4) and nothing that names it
changes.

## 5. Mutation order and crash analysis

`seq` does not use the generic stage/prepare/commit/cleanup/clear protocol of
`l2_containers.md` §2.2; per that section's last paragraph, this is its own
crash analysis against P7. Every mutation has one commit and needs no intent
blob, because blob_db reserves ids without writing (`alloc_id` → bind), a
reserved id is never issued again even across a crash, and an unbound or
deleted id reads `-ENOENT`. Ids are therefore written into their parent
**before** they are bound, and deleted **before** their parent forgets them:

| op | order | commit | residue of a crash |
|---|---|---|---|
| `set`, slot occupied | update the element | that update | none |
| `set`, empty slot | `alloc_id`; at depth 2 with no live leaf, `alloc_id` the leaf and write the root naming it; write the id array naming the element; bind the element | the bind (below `len`) | a slot or root naming an unbound id — reads empty, nothing on flash |
| `set`/`append` at or past `len` | release any residue in `[len, index)`; as above; write the root with the new `len` | the root write | a bound element at the index, past `len` — named by its id array, reused by the next `set` there, released by `truncate`/`destroy` |
| `del` | delete the element; clear the slot | the delete | a slot naming a deleted id — reads empty |
| `truncate`, shrinking | write the root with the new `len` and `trim_from = len`; release every id at or past `trim_from` (elements, then leaves wholly past it, rewriting the leaf it cuts through); write the root clearing `trim_from` and the released children | the first root write | ids past `len`, still named; finished by the next mutation |
| `truncate`, growing | release any residue in `[len, new_len)`; write the root with the new `len` | that write | none |

The generic protocol says a dangling reference is impossible and, if seen, an
anomaly to repair. Here it is deliberate: a slot names an id *before* the id
is bound, and an element is deleted *before* its slot is cleared, so a slot
whose id does not resolve is the ordinary encoding of "empty". That is still
P7 — a reference that does not resolve is absent — and it is what keeps one
commit per mutation. Since every blob is named from the moment it exists
until the moment it is gone, a crash never leaves a blob that nothing names.

Three rules make the table hold:

- **`set` binds only an id it has just reserved, or one that resolves.** A
  slot whose id answers `-ENOENT` gets a fresh `alloc_id`, because the
  sequence cannot tell an id reserved but never bound from a deleted one, and
  binding a deleted id is undefined (L1 D3). The same holds for leaves.
- **A pending trim is finished before any other mutation.** `trim_from` is
  inline in the root, as `logring` keeps its eviction range
  (`doc/impl/l2_logring.md` §5), so an interrupted `truncate` is completed by
  whichever mutation comes next — releasing everything at or past it is
  enough, because nothing past `len` is visible. A failure there leaves the
  mark for the next attempt.
- **`len` is never raised over residue.** A fill at or past `len` binds its
  element before the root write that raises `len`, so a crash can leave a
  bound element past `len`. Before `len` is raised over a gap — a `set`
  further out, a growing `truncate` — the gap's ids are released, so residue
  never becomes visible as data nobody wrote; a `set` at the residue's own
  index reuses it. In the normal case the gap holds nothing and the check is
  reads only.

The crash suite (`tests/lib/containers/seq/src/crash.c`) cuts power after
every write of every mutation at both depths, and while a mutation is
finishing an interrupted shrink, and checks that the remounted sequence is
wholly old or wholly new, that progress is monotonic, that a retry and a
further mutation succeed, and that `destroy` brings `blob_db_count()` back to
exactly where it was before the sequence was created.

## 6. Destroy

Destroy (`l2_containers.md` §2.4) rewrites the root with magic `'CSQD'` —
every op answers `-ENOENT` from then on — then releases every id the root
reaches, past `len` too so crash residue goes with it: each leaf's elements,
then the leaf; the root last. `-ENOENT` from any delete counts as done, and a
leaf that keeps an element it failed to release is kept too, so a repeat
resumes where the last attempt stopped.

## 7. Invariant checklist (`l2_containers.md` §5)

1. Single-integer reachability — every element and leaf is named from the root.
2. Typed root — `'CSEQ'` magic and version.
3. One commit point per mutation — §5.
4. O(1) RAM — no handle state; every op starts from the root.
5. Bounded stack — a few locals; no recursion.
6. Shared working memory — the root and one leaf are held in the two
   buffers all L2 containers share; seq has no buffer of its own.
7. Resumable destruction — §6.

## 8. Open items

- **Inline small elements.** Elements of up to 7 bytes could live in the slot
  itself, saving a read and a blob each. The contract allows it; not planned
  for v1.
- **Depth-1 double root write.** A depth-1 fill at or past `len` writes the
  root twice (§4). Folding the two would need the slot and the new `len` in
  one write before the element is bound, which makes an unbound id visible
  below `len` — legal (it reads empty), but it turns a cut fill into a
  visible empty slot instead of the old state. Kept as is.

## 9. History

Until 2026-11 `seq` was specified as a byte stream — a chain of chunk nodes
behind `len/read/append/truncate` on bytes — meant for file bodies. L1
decision D4 (amended; proposal D10) moved large values into L1 itself, with
O(1) seek and pread/pwrite, and blobfs bodies are L1 blobs, so that role is
gone. The shape was redefined around what L1 cannot do: many separately
replaced values under one root.

Implemented 2026-12. Changes from the draft layout: `trim_to` dropped (a
pending trim releases everything at or past `trim_from`); the destroying flag
became a second magic; the root records `leaf_slots`; new leaves are reserved
and named before they are written, like elements; and the gap rule (§5) was
added.
