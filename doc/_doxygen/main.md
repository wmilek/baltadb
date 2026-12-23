# API Reference

This is the API documentation for [BaltaDB] — a crash-safe, layered
key-value storage stack for Zephyr.

The public headers live under `include/app/lib/` and are grouped by layer:

- **blob_db** (L1) — stable `uint64_t` id → blob, crash-atomic per operation.
  The always-present core; everything else is built on it. Add-on headers:
  UBI backend hooks, inspection, flash I/O counters and test hooks.
- **rootreg** (L1½) — the root registry: compile-time key → structure root id,
  owner of id = 1.
- **Container shapes** (L2) — `map_ops` / `seq_ops`, the abstract shapes an
  interface binds to.
- **Containers** (L2) — `kvhash`, a hash map implementing `map_ops`, and
  `logring`, a bounded per-entry log with its own API.
- **kvdb** (L3) — string key → value store over any Map container.
- **blobfs** (L3) — paths and files over Map containers, with an optional
  Zephyr file-system (VFS) binding.

The design documents behind these APIs — layer contracts, atomicity model,
on-flash formats and their rationale — are published next to this reference
as the [design documentation].

[BaltaDB]: https://github.com/wmilek/baltadb
[design documentation]: https://wmilek.github.io/baltadb/
