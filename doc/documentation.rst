BaltaDB
=======

**BaltaDB is an embedded database system for Zephyr.** It keeps a device's
persistent data — configuration, records, files and logs — in on-chip or
external flash, and makes every change atomic: after a power cut the data is
either as it was before the change or as it is after it, never in between. It
is built for small microcontrollers: RAM use is bounded and set at build time,
there is no index to rebuild and no journal to replay when the device boots,
and an image links only the parts its Kconfig selects.

What is in the package
----------------------

**Ways to store data** — the APIs firmware calls:

- **kvdb** — named key-value stores: string keys, byte values.
- **blobfs** — files and directories. It can be mounted as a Zephyr file
  system, so the ordinary ``fs_*`` API, the file-system shell and MCUmgr reach
  the same data.
- **Your own data model** — an application can build its own access layer on
  the containers below. ``app_cbor_persondb`` is a worked example: a CBOR
  person and credential database of 8 000 records, with the practices a
  product needs.

**Data structures** that those APIs, and applications, are built from: a hash
map (``kvhash``) and a bounded log of records (``logring``), with an ordered
map, a list and a sparse sequence in the same design. Each structure stays
consistent across a power cut on its own.

**The engine** underneath:

- ``blob_db`` — a store of objects addressed by stable 64-bit ids. Every
  write, update and delete is atomic against power loss. Large objects are
  split into segments transparently, small changes can be stored as deltas,
  and maintenance such as compaction can run in the background.
- **The root registry** — the one well-known entry point from which every
  structure in the database is found again after a reboot.
- **Two flash back ends** — a UBI volume, with wear leveling, bad-block
  handling and authenticated metadata (the default), or a raw flash
  partition.

**Tools**: shell commands to inspect, maintain, mount and format a store, and
a diagnostics firmware, :doc:`tools/app_diag`, used three ways: as an
interactive shell on the device; on the device with a host script that
collects, checks, unpacks and restores the store's objects (the
:doc:`tools/blob_db_export`); and built for ``native_sim``, on a dump of the
flash. It works at three levels: the raw partition (L0), the objects (L1), and
the structures decoded from them (L1½–L3).

**Evidence**: unit and crash-injection test suites, benchmarks of every layer
on real boards (nRF5340 DK, nRF52840 DK, Seeed XIAO nRF52840 Sense and
``native_sim``), and a breakdown of the flash footprint by layer and option.

Reading these pages
-------------------

- **New to BaltaDB** — read :doc:`architecture` for how the parts fit
  together, then :doc:`principles` for the rules every part follows.
- **Building an application** — :doc:`application_model` recommends how to lay
  out an application's data; the
  `README <https://github.com/wmilek/baltadb#readme>`_ explains how to build,
  configure and test; the `API reference <doxygen/index.html>`_ documents every
  public header.
- **Working on a layer** — *Design — contracts* states what each layer
  provides and what the layer above may rely on. *Design — implementation*
  explains how each part is built today, including what it does not do yet.
- **Want to help?** — :doc:`contributing` has something for everyone, from
  running a test on your own board to building an application.
- **History** — *Design — proposals* records how the design got here. Each
  proposal states its status at the top; only what has been folded back into
  the contract and implementation documents is current.

.. toctree::
   :maxdepth: 1
   :caption: Get involved

   contributing

.. toctree::
   :maxdepth: 1
   :caption: Design — contracts

   architecture
   principles
   layers/l0_flash
   layers/l1_blob_db
   layers/l1_model_container
   layers/l1_model_container_list
   layers/l1_root_registry
   layers/l2_containers
   layers/l3_interfaces
   application_model

.. toctree::
   :maxdepth: 1
   :caption: Design — implementation

   impl/l1_bucketlog
   impl/l0_backends
   impl/l2_kvhash
   impl/l2_logring
   impl/l2_seq

.. toctree::
   :maxdepth: 1
   :caption: Tools

   tools/app_diag
   tools/blob_db_export

.. toctree::
   :maxdepth: 1
   :caption: Design — proposals

   proposals/2026-08-09-large-payloads
   proposals/2026-08-09-large-payloads-cost
   proposals/2026-08-09-kvhash-impact
   proposals/2026-08-09-rootreg-kvdb-impact
   proposals/2026-08-09-implementation-plan
   proposals/2026-08-20-kvhash-second-level
   proposals/2026-10-08-logring
   proposals/2026-10-09-kvhash-spill
   proposals/2026-10-28-master-log
   proposals/2026-11-01-master-log-implementation-plan
   proposals/2026-11-02-kvdb-tools
   proposals/2026-10-15-data-protection
   proposals/2026-10-15-blob-db-protection

.. toctree::
   :maxdepth: 1
   :caption: Design — reviews

   reviews/2026-07-26-design-doc-review
   reviews/2026-12-23-published-docs-review
