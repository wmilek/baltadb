# Published-documentation review — 2026-12-23

Scope: everything published at <https://wmilek.github.io/baltadb/> as of
`main` @ `32ec647` — the Sphinx site built from `doc/` (index, architecture,
principles, application model, the seven layer contracts, the five
implementation documents, the export tool, the eleven proposals and the
2026-07-26 review) and the Doxygen API reference under `doxygen/`, plus
`README.md`, which the site sends readers to. Every finding below was checked
against the code on that commit; line numbers refer to it. Findings that could
not be confirmed were dropped.

How it was checked: a local build of both generators (Sphinx 9.1, MyST 5.2,
Doxygen 1.9.8) with Sphinx's suppressed warnings turned back on and Doxygen's
`WARN_IF_UNDOCUMENTED` / `WARN_NO_PARAMDOC` enabled; a link check of every
`<a href>` in the built HTML; probes of the live site; and a line-by-line
cross-check of each page against `lib/`, `include/app/lib/`, Kconfig, `tests/`
and git history.

---

## 1. Verdict

The build is healthy: `-W` passes (the only warning is intersphinx reaching
docs.zephyrproject.org), no internal link is broken, every page has one H1, and
the export-tool page's worked example recomputes exactly. The on-flash format
descriptions in `impl/l1_bucketlog.md` — master and bucket headers, slot,
seal, index, segment and delta headers, payload caps, record counts — match
the code.

The problem, as in the July review, is **staleness**, now at a larger scale:
the code has moved through large payloads, master-log, DELTA, kvhash
second-level and spill, logring, blobfs and the BaltaDB rename, and the
overview and contract pages have not followed. The worst consequences for a
reader:

1. Pages state as current things that do not exist (`blob_db_multi_*`,
   `CONFIG_BLOB_DB_PARTITION_LABEL` naming the partition, `kvdb_config.
   initial_capacity`, `CONTAINER_*` Kconfig symbols, kvlist/kvtree backends).
2. Pages state as future, or omit, things that ship (blobfs, logring, pread,
   DELTA, UBI reclaim in `maintain`).
3. Proposals sit next to contracts with no marker of which is normative, and
   three of the status lines that do exist are wrong.
4. The P7 "no permanent leak" promise, repeated across L2 and L3, is not met
   by any shipped container or interface; the gap is admitted only in code
   comments.
5. ~750 `§` cross-references and ~200 backticked `.md` paths are plain text:
   the site has essentially no in-body hyperlinks.

---

## 2. Site and build plumbing

| # | Sev | Finding | Fix |
|---|---|---|---|
| S1 | high | **Old project URLs.** `doc/_doxygen/main.md:20-21` (shown on the live Doxygen index) and `README.md:3-12` link to `wmilek/key_value_db` and `wmilek.github.io/key_value_db`. The old Pages URL returns **404** — GitHub does not redirect Pages after a rename. `README.md:169-249` also builds `key_value_db/…` workspace paths; `west init -m …/baltadb` checks out into `baltadb/`. | Replace with `baltadb` everywhere, including `.github/workflows/build.yml` and the `app_perf_l0` READMEs. |
| S2 | medium | **The logo is not published.** #76 added `doc/_static/logo/*.svg`, but `conf.py` sets neither `html_static_path` nor `html_logo`; `/baltadb/_static/logo/armadillo.svg` is 404 on the live site. Doxygen's `PROJECT_LOGO` is empty. | `html_static_path = ['_static']`, `html_logo = '_static/logo/armadillo-lockup.svg'`, optionally `html_favicon`; set `PROJECT_LOGO`. |
| S3 | medium | **No in-body hyperlinks.** Cross-references are `§n` text and backticked paths (`` `l2_containers.md` `` 23×, `` `doc/impl/l1_bucketlog.md` `` 18×, …). The only relative links site-wide are two, between `tools/blob_db_export.md` and the kvdb-tools proposal. Repo files (`app_cbor_persondb/FINDINGS.md`, sources) and PR numbers cannot be reached from the site at all. | MyST links for pages (`[l0_flash](layers/l0_flash.md#…)`, with `myst_heading_anchors = 3` for § targets); absolute GitHub URLs for repo files and PRs. Do it incrementally, starting with the document maps. |
| S4 | medium | **Proposals are not marked non-normative.** `index.rst` lists them under "Design — proposals" with no warning; the only statement that they are non-normative is a table cell in `architecture.md:25`. | A one-line note in `index.rst` and a status banner (MyST admonition) per proposal — see §5. |
| S5 | medium | **`doc/zephyr.rst` is template text** from the example application ("You can reference Zephyr documentation items…") and occupies a top-level nav section. | Delete, or turn into a real "Zephyr integration" page (module, T2 workspace, zephyr-ubi pin). |
| S6 | low | `~~strikethrough~~` renders literally (3× in `proposals/2026-08-20-kvhash-second-level.md:560,561,1350`). | `myst_enable_extensions = ['strikethrough']` or reword. |
| S7 | low | Unlabelled code fences go through the Python lexer; ASCII diagrams and C-ish pseudocode get spurious colouring. | `highlight_language = 'none'` in `conf.py`, or label fences `text`. |
| S8 | low | Dead config: `suppress_warnings = ['myst.header', 'myst.xref_missing']` suppresses nothing today (a build without it is clean) and would hide future broken xrefs; `templates_path = ['_templates']` names a missing directory. | Drop both. |
| S9 | low | `release = '1.0.0'` (and Doxygen `PROJECT_NUMBER`) appears in every page title; there are no tags, and the master-log proposal says nothing runs the stack in production yet. | Drop the version or derive it from a tag. |
| S10 | low | `application_model` sits under "Design — contracts" but its own status says "recommendations — nothing enforces them". | Move to its own caption or the top of the overview. |
| S11 | low | No sitemap; Search Console is verified (`_extra/`). | Optional: `sphinx-sitemap` with `html_baseurl`. |

---

## 3. Overview pages (`index`, `architecture`, `principles`, `application_model`, README)

**High**

- **`architecture.md:61-64` — blobfs "scaffolded… not yet implemented".** It is
  implemented (`lib/blobfs/blobfs.c`, 1 043 lines; `tests/lib/blobfs`);
  README:128 and `l3_interfaces.md:3` say so.
- **`architecture.md:154-159` — composition table.** `KVDB` + `KVLIST`/`KVTREE`
  are not selectable (`lib/kvdb/Kconfig` has only `KVDB_DEFAULT_BACKEND_HASH`;
  kvlist/kvtree are 9-line skeletons); the symbols are `BLOBDB_KVDB` /
  `BLOBDB_BLOBFS`; rootreg is omitted; "`BLOBFS` (+ `LARGE_PAYLOADS` for files
  past one slot)" is false — `BLOBFS_FILE_MAX = CONFIG_BLOB_DB_MAX_PAYLOAD_LEN`
  (`blobfs.h:88`), `-ENOSPC` above (`blobfs.c:666`). README:326-332 has a
  correct version.
- **`architecture.md:164-176` — end-to-end walk.** kvhash hashes with
  `crc32_ieee`, not `fnv1a` (`kvhash.c:222`), and may be two-level; kvdb opens
  through `rootreg_get_or_create(ROOTREG_KEY(KVDB_MAGIC, name_hash))` → meta blob
  → structure root (`kvdb.c:149-151`), not `rootreg_get(('KVDB',0))` → hash
  root; `kvdb_set` lacks its `db` argument; the diagram shows `flash_area` as
  L0 although UBI is the default.
- **`architecture.md:113-115`** says mount "does not yet reliably refuse the
  wrong" backend; `l0_flash.md:112` and README:235 say it refuses in both
  directions without writing.
- **`principles.md:55` (P6)** names the L0 contract as `flash_area`; P1 in the
  same file, `architecture.md:90` and `l0_flash.md` §1.1 say it is the
  `blob_db_store` seam.
- **README:452** pins zephyr-ubi "`v0.1.0`"; `west.yml` pins `v0.1.3`.

**Medium**

- Principles cited as "P1–P8" (`architecture.md:12`, README:376); P9 exists.
- **logring is missing** from both stack diagrams (`architecture.md:73`,
  README:90), "four providers behind two shapes" (`architecture.md:132`), the
  README status/doc/layout tables, and the Doxygen main page (which also omits
  blobfs).
- Document maps incomplete: `architecture.md` §1 lacks `impl/l2_kvhash` and
  `tools/blob_db_export`; README lacks `impl/l2_kvhash`, `l2_logring`,
  `l2_seq`, `tools/`.
- README status table: "3 pinned scenarios" for flash_area (testcase.yaml has
  15 flash_area + 9 UBI); kvhash "tested via kvdb" only (`tests/lib/containers`
  exists); no rows for `DELTA`, `MAINT_WORK`, `SHELL`; "two targets"
  (README:205) — CI also builds nRF52840 DK and XIAO.
- "One flash read" to reopen (README:45, `architecture.md:174`) overstates it:
  id 1, the meta blob, and mount's master/root reads. Say "a few bounded reads,
  no scan, no rebuild".
- `principles.md:34-35`: slot index "filled by the scan mount already does";
  Kconfig help says it is built as buckets are walked, not at mount.
- `architecture.md:178-180` "No other initialization order exists"; the blobfs
  VFS mount calls `blob_db_mount()` and `rootreg_init()` itself
  (`blobfs_zephyr_fs.c:587-593`).
- No glossary or reading path for newcomers: L1½ vs "L1.5" (groups.dox,
  rootreg Kconfig), i-node, shape, slot, bucket, master, id = 1 are used
  before they are defined; `index.rst` should point app writers to
  `application_model` and the README.

**Low** — `principles.md:22` "stack buffers (≤ one sector, 4 KB)" (the sector
buffer is `.bss`, up to 64 KB); "impl §13.1" is a list item, not a heading;
`architecture.md` §7 layout omits `samples/`, several apps and `logring.h`.

---

## 4. Layer contracts (`doc/layers/`)

### L0 / L1 — `l0_flash.md`, `l1_blob_db.md`

**High**

- **`CONFIG_BLOB_DB_PARTITION_LABEL` does nothing.** `l0_flash.md:137-138` and
  `impl/l0_backends.md:33-34` say it names the partition "under either
  backend"; both backends hard-code `PARTITION_ID(storage_partition)`
  (`blob_db_store_flash.c:20`, `blob_db_store_ubi.c:46,343`).
  `blob_db.h:172` documents a mount `-ENODEV` for a missing label that cannot
  happen. Honour the symbol or deprecate it.
- **Batch operations documented as public API.** `l1_blob_db.md:194-223,
  390-396` show `blob_db_multi_*` inside the "Public API
  (`include/app/lib/blob_db.h`)" block behind `CONFIG_BLOB_DB_MULTI`; neither
  exists anywhere in the code. Move to a "specified, not implemented" section.
- **`l1_blob_db.md:263-264`** calls pread "Planned extension (specified, not
  yet part of the header)"; the same section (173-188) and §5.4 document it as
  shipped, and `blob_db_size/read/write` are in `blob_db.h`. Delete the
  paragraph.
- **The L0 seam is incomplete.** `l0_flash.md` §2 lists "five calls and three
  geometry fields"; `blob_db_store.h` also obliges every provider to
  implement `replace` (+ `replace_is_atomic`), `open_found_damage` ("under-
  reporting is not allowed", relied on by mount's doubt rule), `maintain`, a
  `discard` flag on `open`, and a `preformat` geometry field.

**Medium**

- `l1_blob_db.md:13-14, 40-43` still draw L1 on `flash_area` ("fixed partition
  today, FTL later").
- API block omits `blob_db_erase_all`, `BLOB_DB_INVALID_ID`,
  `blob_db_maintain` / `maint_start/stop` and their result struct, and `-EFBIG`.
- `iterate` on a segmented object hands the INDEXED slot's segment table, not
  the content (`blob_db.c:4280-4298`); the contract says "payload".
- R7 "transient buffers are stack-allocated" (`l1_blob_db.md:119`) — they are
  static `.bss`, and `l1_bucketlog.md` cites that move as honouring R7.
- D1 shows `choice BLOB_DB_ALLOCATOR`, which does not exist; format resets the
  id counter to 2, not 1 (`blob_db.c:645`).

### L1 model container / rootreg — `l1_model_container*.md`, `l1_root_registry.md`

- **High — collisions are not detected on the main path.**
  `l1_root_registry.md:296-299` says registering an existing key fails with
  `-EEXIST` so a collision surfaces on first boot; only `rootreg_set` does.
  `rootreg_get_or_create`, which kvdb and blobfs use, returns the existing id
  (`rootreg.c:185-188`): two modules picking the same key silently share a
  root. State it, and require clients to check an owner tag (kvdb does, via its
  stored name).
- Medium — status line "specified, pre-implementation" (`:3`) although rootreg
  ships; example key `'BLFS'` is `'BFS1'` in code; `('KVDB',0)` is not how kvdb
  keys itself; §9 refers to an "ad-hoc fixed-field root blob" that is gone.
- Medium — the model map (`l1_model_container.md`) is not the "verbatim"
  reference it claims: overwrite is a §8.2 replacement, not one `update`
  (`model_container_map.c:465-473`); §8.2 cites an "immutable profile (D2)"
  that D2 rejected; a dangling entry is skipped, not dropped.
- Low — "LE" fields are host-order packed structs; the doc's `ROOTREG_KEY`
  lacks the header's `(uint32_t)` cast (a magic ≥ 0x80 would sign-extend).

### L2 — `l2_containers.md`

- **High — P7 "no permanent leak" is not met.** §2.2, §5.3 and §8.6 require
  every mutation to be leak-free; kvhash has no intent and leaks a fresh bucket
  or spilled blobs on a crash (`kvhash.c:976, 1104-1110, 1136-1140`), logring
  leaks failed suffix deletes and interrupted destroys, and the shared intent
  helper is "NOT YET IMPLEMENTED" in Kconfig. The "store-level GC" that
  `impl/l2_logring.md:83,105` relies on does not exist. Add an explicit
  "known deviations — bounded leak until sweep O1" note, or fix the code.
- **High — Kconfig, header list and container table are fiction.** `CONTAINER_*`
  / `menuconfig BLOB_CONTAINERS` vs real `BLOB_CONTAINER_*` and a plain
  `menu`; `CONTAINER_KVHASH_BUCKETS default 64`, `KVLIST_INLINE_MAX`,
  `KVTREE_FANOUT` do not exist while `KVHASH_MIN_BUCKET_BYTES`,
  `KEY/VAL_INLINE_MAX`, `REPLACE_IN_PLACE`, `LOGRING_CHECKPOINT` are missing;
  "kvhash selects kvlist" contradicts §4.3; logring is described as "one
  i-node payload, 20-byte header" (it is a per-entry chain with a 56 B root);
  §7 lists `seq_ops.h map_ops.h seq.h kvlist.h kvtree.h` — the headers are
  `shape_map.h shape_seq.h kvhash.h logring.h`.
- **High — present tense for unimplemented containers.** Status "draft
  (pre-implementation)" while kvhash and logring ship; seq, kvlist and kvtree
  are skeletons yet get cost tables and guarantees. Add a Status column.
- Medium — wrong-type root error: contract says `-EINVAL`, kvhash returns
  `-EIO`, logring `-ENOTSUP`; `seq_t`/`map_t` handles do not exist; Map op list
  omits `stat`/`map_info`; §4.4 promises a callback `iterate` that §3 says
  neither shape has; logring deletes its root first (contra §5.6), returns 0
  for already-gone (contra §2.4 `-ENOENT`), and returns `-EMSGSIZE`, not
  `-ENOSPC`, for an oversized record; `:291` cites a non-existent
  `l2_kvhash.md §1.2`.

### L3 — `l3_interfaces.md`

- **High — `struct kvdb_config` is not the real one** (`:75-78`
  `initial_capacity`); the header has `expected_entries`,
  `typical_entry_bytes`, `max_entry_bytes`, and set fields are *binding*, not a
  "preference" (`shape_map.h:43-46`).
- **High — blobfs unlink violates the L2 destroy-holder rule:** it drops the
  name first and then destroys (`blobfs.c:843-852`), contra
  `l2_containers.md:83-88`.
- Medium — Kconfig block: `SETTINGS_KVDB depends on KVDB` (symbol is
  `BLOBDB_KVDB`), `BLOBFS_DIR_*` select `CONTAINER_*`, `KVDB_BACKEND_KVLIST`
  is an enum value of an unimplemented backend; blobfs API block lists
  `blobfs_stat_t` and `blobfs_readdir` (neither exist) and omits
  mount/unmount/lookup/opendir/`_id` calls; file-size limit stated both ways
  (`:119-121` vs `:216-218`); "L3 defines no on-flash format" while kvdb and
  blobfs both have versioned metas; "an interface is not a singleton" does not
  hold for blobfs (single key `BFS1,0`); `-ENOTSUP` means both "backend not
  compiled" and "registry not bootstrapped".

---

## 5. Implementation documents (`doc/impl/`)

### `l1_bucketlog.md`, `l0_backends.md`

- **High — CRC failure stated both ways.** §3.4 (`:311-318`) correctly says a
  failed CRC "deliberately does *not* end the log" (the code steps over it,
  `blob_db.c:1318-1370`); §6 (`:788`), §6.2, the §10 table and test item 10
  still say "CRC fails → treated as end-of-log". Rewrite as "a CRC failure
  hides only that slot; an unsizable header ends the log".
- **High — `l0_backends.md:123-126`** "blob_db does not run
  `UBI_MAINTENANCE_RECLAIM`"; its own §Maintenance and the code
  (`blob_db_store_ubi.c:530-534`) say it does.
- Medium — compaction is a single `replace` on UBI with `ATOMIC_REPLACE`, and
  is not "the only thing that erases" (`:88-94`); "one erase instead of five" is
  three (`blob_db.c:2627,2662,2666`), and the Kconfig help repeats it with a
  "COMPACTING master" that no longer exists; inspect's "torn" category is
  misdescribed; the shell command list misses `export`, `maintain` (which
  writes) and the `SHELL_ADMIN` group; §7 Kconfig lists `BLOB_DB_MULTI` and
  omits ~15 real symbols; §8 lists a non-existent `alloc_bucketlog.c`; test
  scenario counts are stale.
- Low — list numbering 13, 16, 14, 15 renders renumbered; "no second sector
  image" (DELTA adds `g_cbuf`); `BLOB_DB_ASSERT_BOUND` not marked open; "no
  `write_cursor[N]`" needs "unless `SLOT_INDEX`"; Appendix B still says max
  payload is one sector and pread is future; `W = flash_area_align()` should be
  the store's `write_align`.

### `l2_kvhash.md`, `l2_logring.md`, `l2_seq.md`

- **High — kvhash enumeration order** (§4.1) omits the fingerprint: the code
  orders by `(top, sub, klen, fingerprint, key bytes)` (`kvhash.c:1224-1250`),
  deliberately, so a spilled key's blob is read only on a fingerprint tie.
- **High — kvhash geometry (§1.1)** is wrong at the default payload: the flat
  limit is `min(255, MAX_BUCKETS)` (31 at 256 B), so 128 entries already builds
  depth 2 with a 255-bucket floor (16×16); `MIN_BUCKET_BYTES` is a Kconfig
  option, not one of "five constants".
- **High — kvhash destroy (§3.4)**: sub-directory ids are not copied into the
  bucket buffer — the top is re-read per sub-map (`kvhash.c:1664`), and
  `bkt_buf` is busy releasing spilled blobs throughout.
- Medium — logring's "fall back to a walk from `head_id`" does not exist (state
  the tail-is-never-evicted invariant instead); epoch 0 is an unchecked
  wildcard (`logring.c:509`); ids are not reused after destroy+recreate (only
  after a reformat); the cited crash harness is not in the repo; seq's
  "released by truncate/destroy" residue past `len` can be resurrected by a
  growing `truncate`/`set` (a design bug for the future implementation);
  element size limit contradicts `l2_containers.md` §4.1.
- Low — kvhash "Status: v1" vs format `KVHASH_VERSION 3`; "4091 at 32 KB" is
  4092; "single-threaded per blob_db v1" (blob_db has a mutex now — the real
  reason is the static buffers); logring structs shown without `__packed`.

### `tools/blob_db_export.md`

Accurate; recomputed CRCs match. Two nits: the import buffer is "4096 B with
large payloads", not "one slot's payload (4 KB)"; "its callback must not read"
is not a contract rule — the real reason is the segment-table payload (§4 L1).

---

## 6. Proposals and the July review

| Proposal | Actual status | Page says | Suggested banner |
|---|---|---|---|
| 2026-08-09-large-payloads | Implemented (#10, `e80f404`); versioning superseded by major 5 + feature bits | **"proposal / for review"** — wrong | Implemented in #10; versioning superseded by master-log. |
| …-large-payloads-cost | Decided, implemented in #10 | "for decision" — wrong | Decisions taken; implemented in #10. |
| …-kvhash-impact | Superseded by second-level + spill | no status | Historical. |
| …-rootreg-kvdb-impact | Held; value ceiling lifted by spill | no status | Historical. |
| …-implementation-plan | Executed in #10 (still says format major 1; code is 5) | no status | Executed. |
| 2026-08-20-kvhash-second-level | Implemented | ✓ | — (add backlink from `l2_kvhash.md`) |
| 2026-10-08-logring | Implemented (`824042b`) | "accepted" — understated | Implemented; see impl/l2_logring. |
| 2026-10-09-kvhash-spill | Implemented (`7c34a57`) | ✓ | — |
| 2026-10-28-master-log | Phases 1 **and 3 (DELTA, #116)** implemented; phase 2 open | **"phases 2, 3 … open"** — wrong | Phases 1 and 3 implemented; phase 2 and fuse trips open. |
| 2026-11-01-…-implementation-plan | Executed (#101–#104) | no top status; PR table stops at #102 | Executed. |
| 2026-11-02-kvdb-tools | Partially implemented, open | ✓ | — |

Also: `large-payloads` §7 Kconfig defaults contradict what shipped
(`MAX_PAYLOAD_LEN` 2016 with LP, `MAX_OBJECT_LEN` 131072, `MAX_SEGMENTS` 128);
`kvdb_book` references point to a repository readers cannot reach.

**2026-07-26 review** — the page has no disposition note. Fixed: F1, F2, S1,
`rootreg_init`. Partly fixed: F3 (`erase_all` and the phantom
`BLOB_DB_MULTI` still open), F4 (R7 wording), F5 (`write_cursor[bid]`
pseudocode at `l1_bucketlog.md:491`; `blob_db.h:105,388` still point to the
wrong document / a non-existent §11), F6 (`l2_containers.md` names). Open: S2,
S4 (`architecture.md` §2 still draws L1½ between L2 and L1). Superseded: S3.
Add a short "Disposition" section.

---

## 7. Doxygen API reference

**High (wrong return codes)**

- `kvdb_open` (`kvdb.h:116`): "registry not bootstrapped" is documented as
  `-ENODEV` but surfaces as `-ENOTSUP` (`rootreg.c:78` → `kvdb.c:151-154`);
  `-EINVAL` omits cfg rejection by `map_ops.create`.
- `rootreg_init` (`rootreg.h:53`): a foreign payload larger than `rr_image`
  returns `-ENOMEM`, not the documented `-ENOTSUP` (`rootreg.c:72-75, 120`).
- `blob_db_mount` (`blob_db.h:172`): the `-ENODEV` "partition_label" line (see
  §4); `-EINVAL` for a too-small partition is undocumented.

**Medium**

- **Two pages publish empty:** "flash I/O counters" (`blob_db_iostats.h`) and
  "test hooks" (`blob_db_test.h`) are inside `#if defined(CONFIG_…)` and
  `PREDEFINED` does not define them. Use `|| defined(__DOXYGEN__)` as
  `blob_db.h:545` does.
- **kvhash, the only real Map container, is invisible**: `kvhash.h` has no
  `@file`/`@ingroup`, so `kvhash_map_ops` and `kvhash_set_inline_max` appear
  only in the source listing.
- **Example-application leftovers** shown as BaltaDB: "Out-of-tree driver
  classes › Blink drivers" and "Custom library"; `groups.dox:14-15` even says
  "and the out-of-tree library example". `EXCLUDE` them and drop the
  `drivers` group and `EXCLUDE_SYMBOLS = z_impl_*`.
- Missing codes: `map_ops.get/del` and `kvdb_get/delete` lack `-EIO`;
  `kvdb_delete` `-EINVAL`; `blob_db_iterate` `-EINVAL` (NULL cb) and the
  documented `-EIO` is never returned (an unreadable bucket is skipped);
  `blob_db_delete` `-EINVAL` for a segment id; rootreg calls lack
  `-ENODEV`/`-EIO`.
- `kvdb_has` is "true iff `kvdb_get` would find the key" but returns
  `rc != -ENOENT`, i.e. true on `-EIO` (`kvdb.c:222`) — fix the code.
- "Single-threaded … like blob_db v1" in six headers; blob_db now has a mutex.
- `WARN_AS_ERROR = YES` with `WARN_NO_PARAMDOC = NO`: 27 missing
  `@param`/`@return` (blobfs 17, rootreg 5, kvdb 3, blob_db 1, inspect 1) go
  unnoticed. Fix them, then enable it.
- `main.md` lists blob_db, rootreg, shapes and kvdb only — not blobfs,
  blobfs_fs, logring or the add-on headers — and promises concrete containers
  that are not rendered.

**Low** — remove obsolete `HTML_TIMESTAMP`/`LATEX_TIMESTAMP` (delete, don't
`doxygen -u`, since CI also runs 1.9.6); order groups by layer in
`groups.dox`; undocumented fields (`format_minor`, inspect `id`/`state`,
`blobfs_stat.type`, `logring_t` internals); `GENERATE_XML` has no consumer;
"L1½" vs "L1.5".

Coverage (documented members that render / declared): blob_db 23/23, inspect
52/52, iostats **0/3**, test **0/3**, ubi 4/4, rootreg 8/8, shape_map 18/18,
shape_seq 17/17 (no implementation), kvhash **0/2**, logring 32/32, kvdb
15/15, blobfs 23/23, blobfs_fs 1/1, custom/blink (template) 5/5.

---

## 8. Out of scope but found on the way (code, not docs)

- `kvdb` create can orphan `struct_root` on a crash (`kvdb.c:115-122`); writing
  the meta before `ops->create` and treating `get(struct_root) == -ENOENT` as
  "create in progress" closes it, as rootreg does.
- `kvdb_has` returns true on I/O errors (§7).
- `BLOB_DB_LARGE_PAYLOADS` and `BLOB_DB_UBI_ATOMIC_REPLACE` Kconfig help text
  describe pre-master-log behaviour.
- `seq`'s documented crash residue past `len` would read back as data once seq
  is implemented (§5).

---

## 9. Disposition

### 9.1 Guideline for the content fixes

Decided with the maintainer after this review: **the contract and overview
pages (`architecture`, `principles`, `application_model`, `doc/layers/`)
describe the end goal, in prose a person can read; what the code does not do
yet — limitations, gaps, deviations — is recorded in the implementation
documents (`doc/impl/`).**

This reclassifies part of the findings above. A contract that specifies a
feature the code lacks — batch operations, the partition label, kvlist and
kvtree, the no-leak rule P7 — is not wrong for that reason; what is missing is
the matching entry in the implementation document. What remains a defect is:

- a contract or overview page that states the *current* state wrongly or
  mixes it into the goal ("scaffolded, not yet implemented", "planned
  extension", status lines saying "pre-implementation");
- a contract that contradicts the goal as the code realises it where the code
  is the intended design (enumeration order, the real `kvdb_config`, the real
  Kconfig names, `fnv1a` vs CRC-32);
- an implementation document that contradicts its own code or itself (CRC on
  failure, UBI reclaim, kvhash geometry and destroy, logring's fallback);
- a gap that no implementation document records (the P7 leaks, rootreg
  collisions on `get_or_create`, `PARTITION_LABEL` being ignored).

### 9.2 Fixed with this review (simple technical issues)

- **S1** — `key_value_db` → `baltadb` in every URL and workspace path: README
  (badges, site links, `west init`, build and twister commands), the Doxygen
  front page, `.github/workflows/build.yml` (checkout path and commands), and
  the build instructions in the app, sample and test READMEs. Historical
  measurement records ("measured on key_value_db `<sha>`") are left as written.
- **S2** — logo published (`html_static_path`, `html_logo`, `html_favicon`;
  Doxygen `PROJECT_LOGO`), using the plain armadillo mark. The lockup SVGs
  still draw the old name as outlined paths and need redrawing before they can
  be used.
- **S3 (part)** — the `architecture.md` §1 document map is hyperlinked and
  lists `impl/l2_kvhash.md` and `tools/blob_db_export.md`; `index.rst` links
  the API reference and the README; `myst_heading_anchors = 3` so pages can
  link to sections.
- **S4 (part)** — `index.rst` says that proposals are records and each states
  its status; status lines were corrected or added on eight proposals (§6),
  and the master-log plan's PR table marks #103 and #104 merged.
- **S5** — `zephyr.rst` (template text) removed, with the intersphinx
  extension it alone used; the docs build no longer fetches anything from the
  network.
- **S6, S7, S8** — strikethrough reworded (MyST only supports it in HTML and
  warns under `-W`); `highlight_language = 'none'`; dead
  `suppress_warnings`/`templates_path` removed.
- **Doxygen** — iostats and test-hook pages populated (`|| defined(__DOXYGEN__)`);
  kvhash has its own group with a brief and `@param`s; the example
  application's Blink driver and Custom library are excluded and the
  `drivers` group and `z_impl_*` exclusion dropped; the front page lists the
  whole stack and links the new URLs; obsolete `HTML_TIMESTAMP` /
  `LATEX_TIMESTAMP` removed; "L1½" used consistently.
- **References** — README zephyr-ubi pin `v0.1.3`; "P1–P9"; `l2_containers.md`
  → `l2_kvhash.md` §1.1; `blob_db.h`, `blob_db_internal.h` and the native_sim
  overlay point at `doc/impl/l1_bucketlog.md`; the unit-test plan's list in
  `l1_bucketlog.md` §11 is in order.

### 9.3 Still open

Everything in §3–§7 not listed in §9.2, to be fixed under §9.1. The wrong
return codes in §7 (`kvdb_open`, `rootreg_init`, `blob_db_mount`) and
`kvdb_has` are left for a decision on whether the header or the code is the
intended behaviour.

## 10. Suggested order of work for what is open

1. **Status and tense in the contracts and overviews**: drop "scaffolded",
   "planned extension", "pre-implementation" and similar from
   `architecture.md`, `l1_blob_db.md`, `l1_root_registry.md`,
   `l2_containers.md`; state the goal.
2. **Record the gaps in `doc/impl/`**: the P7 leaks per container and
   interface, `get_or_create` collisions, the ignored partition label, batch
   operations and kvlist/kvtree/seq not yet built.
3. **Correct the contracts where the code is the design**: `kvdb_config`,
   Kconfig names, header list, logring shape, the end-to-end walk.
4. **Contradictions inside implementation documents**: CRC on failure in
   `l1_bucketlog.md`, UBI reclaim in `l0_backends.md`, kvhash order, geometry
   and destroy, logring fallback and epoch 0.
5. **Doxygen return codes**, then turn on `WARN_NO_PARAMDOC`.
6. **Navigation**: hyperlink the remaining cross-references, add a glossary,
   redraw the lockup logo.
