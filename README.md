# BaltaDB

<a href="https://github.com/wmilek/baltadb/actions/workflows/build.yml?query=branch%3Amain">
  <img alt="Build" src="https://github.com/wmilek/baltadb/actions/workflows/build.yml/badge.svg?branch=main">
</a>
<a href="https://github.com/wmilek/baltadb/actions/workflows/docs.yml?query=branch%3Amain">
  <img alt="Documentation build" src="https://github.com/wmilek/baltadb/actions/workflows/docs.yml/badge.svg?branch=main">
</a>
<a href="https://wmilek.github.io/baltadb">
  <img alt="Documentation" src="https://img.shields.io/badge/documentation-3D578C?logo=sphinx&logoColor=white">
</a>
<a href="https://wmilek.github.io/baltadb/doxygen">
  <img alt="API Documentation" src="https://img.shields.io/badge/API-documentation-3D578C?logo=c&logoColor=white">
</a>

**BaltaDB** is an **embedded database system for [Zephyr][zephyr]**. It keeps
a device's persistent data — configuration, records, files and logs — in
on-chip or external flash, and makes every change atomic against power loss.
It is built for small microcontrollers: bounded RAM set at build time, no index
to rebuild at boot, and only the parts Kconfig selects in the image.

The package contains:

- **APIs to store data** — `kvdb`, named key-value stores; `blobfs`, files and
  directories, also mountable as a Zephyr file system.
- **Data structures** to build them and your own data model from — a hash map
  (`kvhash`) and a bounded log (`logring`).
- **The engine** — `blob_db`, a crash-atomic store of objects addressed by
  stable 64-bit ids; the root registry (`rootreg`), from which everything is
  found again after a reboot; and two flash back ends, a wear-leveled UBI
  volume (default) or a raw partition.
- **Tools** — shell commands, a diagnostics firmware (`app_diag`) and an
  export / import format with a host script.
- **Examples and measurements** — API samples, a worked CBOR database
  (`app_cbor_persondb`), benchmarks on real boards, and a footprint breakdown.

**Maturity.** BaltaDB is in active development. It is tested on `native_sim`
and built and measured on four boards, but it has not shipped in a product
yet, and its on-flash format can still change. A build refuses a store in a
format it does not know rather than misreading it, so moving to a new format
means reformatting the partition.

The design documents and the API reference are published at
**<https://wmilek.github.io/baltadb/>**.

[zephyr]: https://github.com/zephyrproject-rtos/zephyr

## Contents

- [Quick start](#quick-start)
- [Using BaltaDB](#using-baltadb)
- [Configuration](#configuration)
- [Samples and applications](#samples-and-applications)
- [How it is built](#how-it-is-built)
- [Status and testing](#status-and-testing)
- [Documentation](#documentation)
- [Repository layout](#repository-layout)

## Quick start

You need a working Zephyr development environment — follow the official
[Zephyr Getting Started Guide][getting_started] first.

[getting_started]: https://docs.zephyrproject.org/latest/getting_started/index.html

### Get the code

The repository is a **Zephyr module plus a set of applications** ([west T2
topology][west_t2]). It can bootstrap a workspace of its own:

```shell
west init -m https://github.com/wmilek/baltadb --mr main my-workspace
cd my-workspace
west update
```

`west update` clones Zephyr with only the modules BaltaDB needs (see the
`name-allowlist` in [`west.yml`](west.yml)), Mbed TLS and TF-PSA-Crypto for
PSA Crypto, and the [zephyr-ubi][ubi] flash virtualization layer.

To add it to a workspace you already have, list BaltaDB and zephyr-ubi in your
manifest's `projects`, and make sure your Zephyr import allows the `mbedtls`
and `tf-psa-crypto` modules, which the UBI back end needs:

```yaml
    - name: baltadb
      url: https://github.com/wmilek/baltadb
      revision: main
    - name: zephyr-ubi
      url: https://github.com/kamil-kielbasa/zephyr-ubi
      revision: v0.1.3
      path: modules/lib/zephyr-ubi
```

[west_t2]: https://docs.zephyrproject.org/latest/develop/west/workspaces.html#west-t2
[ubi]: https://github.com/kamil-kielbasa/zephyr-ubi

### Add it to your application

Three things: Kconfig, a flash partition, and a few calls.

**Kconfig** — enable the engine and the API you want; everything it needs
below is selected for you:

```
CONFIG_BLOB_DB=y
CONFIG_BLOBDB_KVDB=y
```

**Devicetree** — BaltaDB stores its data in the fixed partition with the node
label `storage_partition`. Many boards define one already; to give it more
room, or to move it to external flash, redefine it in a board overlay, as
[`app/boards/nrf5340dk_nrf5340_cpuapp.overlay`](app/boards/nrf5340dk_nrf5340_cpuapp.overlay)
does for the DK's QSPI NOR:

```dts
/delete-node/ &storage_partition;

&mx25r64 {
	partitions {
		compatible = "fixed-partitions";
		#address-cells = <1>;
		#size-cells = <1>;

		storage_partition: partition@0 {
			label = "storage";
			reg = <0x00000000 0x00800000>;
		};
	};
};
```

**Code:**

```c
#include <app/lib/blob_db.h>
#include <app/lib/rootreg.h>
#include <app/lib/kvdb.h>

blob_db_mount();                       /* once, at boot */
rootreg_init();

kvdb_t db;
kvdb_open(&db, "config", NULL);        /* named store; created on first open */

kvdb_set(&db, "wifi.ssid", "home", 4);

char ssid[32];
size_t len;
kvdb_get(&db, "wifi.ssid", ssid, sizeof(ssid), &len);
```

Every call returns 0 or a negative errno; the
[API reference](https://wmilek.github.io/baltadb/doxygen/) lists them. Nothing
is cached across a reboot and nothing is rebuilt at mount: every structure is
reachable from one well-known id, so re-opening a store after a power cut
takes a few bounded reads.

### Build and run the demo

From the workspace top directory:

```shell
# on the host simulator
west build -b native_sim baltadb/app
./build/zephyr/zephyr.exe --flash=/tmp/blob.bin   # run again: the counter advances

# or on hardware
west build -b nrf5340dk/nrf5340/cpuapp baltadb/app
west flash
```

`native_sim` binaries keep the simulated flash in a file, so state survives a
restart the same way it does on a device. Always pass `--flash=`, and give each
application its own file: most of them default to the same `./flash.bin`, and
`app_cbor_persondb` writes it in a 64 KB-sector geometry the others cannot
mount. (`app_diag` takes its image with `--kvdb=` instead.) A debug
configuration is available with `-DEXTRA_CONF_FILE=debug.conf`.

### Supported hardware

| Target | Storage | Used by |
|---|---|---|
| `native_sim` | simulated flash, 8 MB partition | every test suite and sample, and most apps |
| `nrf5340dk/nrf5340/cpuapp` | on-board MX25R64 QSPI NOR, 8 MB | the demo, every benchmark, `app_cbor_persondb`, `app_diag`, `app_footprint` |
| `nrf52840dk/nrf52840` | on-board MX25R64 QSPI NOR, 8 MB | `app_perf_l0`, `app_cbor_persondb` |
| `xiao_ble/nrf52840/sense` | on-board P25Q16H QSPI NOR, 2 MB | `app_cbor_persondb`, `app_perf_blob_db`, `app_perf_kvdb`, `app_perf_mc` |

CI builds all four. Any Zephyr board with a flash driver and a
`storage_partition` should work; these are the ones that are measured.

## Using BaltaDB

### Key-value stores — `kvdb`

The example above. Each store has a name, several can coexist (each takes one
root registry entry), keys are strings and values are bytes. It suits settings
and other flat data.

### Files — `blobfs`

`blobfs` stores files and directories. With `CONFIG_BLOBFS_FS_INTEROP=y` it
registers with Zephyr's virtual file system, so the ordinary `fs_*` API reaches
it — and so does everything built on that API, the file-system shell and
MCUmgr's `fs_mgmt` group included:

```c
static struct fs_mount_t mnt = { .type = BLOBFS_FS_TYPE, .mnt_point = "/blob" };

fs_mount(&mnt);                                            /* brings BaltaDB up */
fs_open(&file, "/blob/wifi.ssid", FS_O_CREATE | FS_O_RDWR);
```

Its test suite runs Zephyr's own file-system conformance tests unmodified
against a blobfs mount. What it does not support yet is listed in
[`doc/layers/l3_interfaces.md`](doc/layers/l3_interfaces.md) §4.

### Your own data model

`kvdb` suits a few settings or one flat map. An application with its own data
model — several collections, a format that changes across firmware versions,
other applications on the same partition — should not be a set of `kvdb`
instances. BaltaDB does not enforce a model, but recommends:

1. **An access interface** that operates on the data model, so the application
   logic calls it and nothing below. Blob ids, hash keys and the like stay
   below it.
2. **One root registry entry** per application: a superblock that references
   every persistent object in use. Registry space is small (8 entries by
   default), so one entry describes a whole subsystem; independent ones in the
   same image, such as a person database and a certificate store, each get
   their own.
3. **CBOR**, if the rest of the system already uses it.
4. **A superblock ready for upgrade and downgrade**: at minimum a version field
   checked against the firmware; in more advanced cases, a way to add
   containers for an old → new upgrade.
5. **No start after a downgrade**: an old firmware does not start a data model
   newer than it.

[`doc/application_model.md`](doc/application_model.md) has the details and
further recommendations. [`app_cbor_persondb/`](app_cbor_persondb) is the
worked example.

## Configuration

Every module has its own Kconfig symbol; a disabled module costs no flash and
no RAM. Selection flows downward — an interface selects the data structure it
needs, data structures depend on `BLOB_DB`, and `BLOB_DB` selects `FLASH`,
`FLASH_MAP` and `CRC` — so invalid combinations cannot be configured.

| Use case | Enable | Image contains |
|---|---|---|
| String key-value stores | `CONFIG_BLOBDB_KVDB=y` | blob_db + rootreg + kvhash + kvdb |
| Files, through Zephyr's `fs_*` API | `CONFIG_BLOBDB_BLOBFS=y` `CONFIG_BLOBFS_FS_INTEROP=y` | + blobfs and its VFS driver |
| A bounded log of records | `CONFIG_BLOB_CONTAINER_LOGRING=y` | + logring |
| Ids and blobs only | `CONFIG_BLOB_DB=y` | blob_db |
| Raw partition instead of UBI | `+ CONFIG_BLOB_DB_BACKEND_FLASH_AREA=y` | drops the UBI back end |
| Objects larger than one slot | `+ CONFIG_BLOB_DB_LARGE_PAYLOADS=y` | + segmented objects |

### Storage back end

`blob_db` stores its data on a **wear-leveled UBI volume by default**; the
builds above get it with no extra flags. To store directly on the raw partition
instead — faster, but with no wear leveling and no bad-block handling:

```shell
west build -b native_sim baltadb/app -- -DCONFIG_BLOB_DB_BACKEND_FLASH_AREA=y
```

Before switching a real device, know that:

- UBI takes its bookkeeping from the heap, which
  `CONFIG_BLOB_DB_UBI_HEAP_SIZE` reserves from the partition size assuming
  4 KB blocks. A board with larger blocks may lower it.
- UBI authenticates its metadata with a key from PSA Crypto. The default is a
  fixed development key that detects damage but not tampering; a product
  provisions its own (`CONFIG_BLOB_DB_UBI_KEY_APP`, see
  [`blob_db_ubi.h`](include/app/lib/blob_db_ubi.h)).
- The two layouts are **not interchangeable**. Mount refuses the wrong one
  without writing to it — `-ENOTSUP` from a UBI build, `-EIO` from a
  `flash_area` build, which cannot tell a UBI store from a corrupt one (with
  `CONFIG_BLOB_DB_AUTOFORMAT_ON_CORRUPT=y` it erases it instead). Erase the
  partition deliberately when switching; `blob_db_format()` does it. The
  measured behaviour is in [`doc/impl/l0_backends.md`](doc/impl/l0_backends.md)
  §4.

### Frequently adjusted options

See the module `Kconfig` files for the rest.

| Option | Meaning |
|---|---|
| `CONFIG_BLOB_DB_MAX_PAYLOAD_LEN` | largest blob that fits one slot (default 256 B, 2016 B with large payloads); also caps the kvhash bucket directory |
| `CONFIG_BLOB_DB_SECTOR_BUF_SIZE` | largest flash sector supported (default 4 KB; 64 KB for the MX25R64 on the DKs) |
| `CONFIG_ROOTREG_MAX_ROOTS` | how many structure roots the registry can hold (default 8) |
| `CONFIG_BLOB_DB_UBI_KEY_APP` | UBI's metadata key comes from the application, not the built-in development key (UBI back end) |
| `CONFIG_BLOB_DB_UBI_HEAP_SIZE` | heap reserved for UBI's bookkeeping; defaults from the partition size (UBI back end) |
| `CONFIG_BLOB_DB_AUTOFORMAT_ON_CORRUPT` | when no master record is usable and the partition is not blank, erase it and start empty instead of returning `-EIO` (default `n`; destroys every blob) |
| `CONFIG_BLOB_DB_DELTA` | store a small change to a large object as a delta instead of a full copy (needs large payloads) |
| `CONFIG_BLOB_DB_MAINT_WORK` | run compaction and other maintenance on a work queue, ahead of the writes that need it |
| `CONFIG_BLOB_DB_SHELL` | shell commands to inspect, maintain, export and import the store (`CONFIG_BLOB_DB_SHELL_ADMIN` adds mount, unmount and format) |
| `CONFIG_BLOB_DB_IOSTATS` | count flash operations and bytes; for benchmarks and regression guards, off in production |

### Large objects

Partial access — `blob_db_size()`, `blob_db_read()` and `blob_db_write()`, so
an object larger than the RAM available is still usable — is always there. By
default an object must still fit one slot, so it is capped by
`CONFIG_BLOB_DB_MAX_PAYLOAD_LEN`.

`CONFIG_BLOB_DB_LARGE_PAYLOADS=y` lifts that cap. A larger object is stored as
segments plus an index at the object's own id, written last so the object
appears atomically. A store that holds large objects records that feature, and
a build without the option refuses to mount it rather than misreading an index
as data.

| Option | Meaning |
|---|---|
| `CONFIG_BLOB_DB_MAX_OBJECT_LEN` | largest object `blob_db_update()` accepts (default 128 KB); mount refuses a build whose geometry cannot reach it |
| `CONFIG_BLOB_DB_MAX_SEGMENTS` | segments per object (default 128) — the RAM knob: two id tables of 8 B per segment, so 16 B each |
| `CONFIG_BLOB_DB_SEGMENT_LEN` | segment size; `0` derives it from the geometry |

## Samples and applications

### Samples

Start here if you are learning the API. Each sample in [`samples/`](samples) is
the smallest complete program that uses **one** API, narrating every call and
its return code on the console — no timing loops, no parameter sweeps, nothing
between you and the calls.

| Sample | Demonstrates |
|---|---|
| [`samples/kvhash/`](samples/kvhash) | the Map data structure (`kvhash_map_ops`): create / get / set / del over a persistent hash map, where its root id comes from, and the errors worth handling (`-ENOMEM` sizing, `-ENOENT`, a full bucket's `-ENOSPC`) |

```shell
west build -p always -b native_sim baltadb/samples/kvhash
./build/zephyr/zephyr.exe --flash=kvhash.bin --flash_erase
```

### Applications

Each application is a standalone Zephyr app. Unlike the samples, these exist to
*measure* and to *probe*: the measuring ones print their timings on the
console and keep hardware-measured reference numbers in a `RESULTS.md` next to
the source.

| Application | What it does | Reference results |
|---|---|---|
| [`app/`](app) | `blob_db` demo: a boot counter kept at the root id, wiped with `blob_db_erase_all()` every 5th boot | — |
| [`app_cbor_persondb/`](app_cbor_persondb) | a CBOR person and credential database — 8 000 people over the Map data structure, with the access decision, crash safety and capacity planning a real product needs. Both a **worked example** of building on BaltaDB and a **probe** of it | [`RESULTS.md`](app_cbor_persondb/RESULTS.md) |
| [`app_diag/`](app_diag) | **diagnostics shell**: exposes the library and Zephyr shell commands (`blob_db`, `flash`, `kernel`, `device`) and mounts nothing on its own; `blob_db mount` and `blob_db format yes` do it when asked. On `native_sim` the store is a partition image (`--kvdb=<file>`), so the same build inspects images offline | — |
| [`app_perf_blob_db/`](app_perf_blob_db) | `blob_db` benchmark: list insert / read / update, large-object read / pread / pwrite, steady-state churn with compaction, and mount at several fill levels | [`RESULTS.md`](app_perf_blob_db/RESULTS.md) |
| [`app_perf_kvdb/`](app_perf_kvdb) | `kvdb` benchmark with **cross-reboot verification**: every value is predicted from a stored generation counter, so a rerun proves the previous run survived, and an interrupted run is detected and proven atomic. Also times kvhash's `count` and a full `next` walk | [`RESULTS.md`](app_perf_kvdb/RESULTS.md) |
| [`app_perf_mc/`](app_perf_mc) | model-container benchmark (map and list) — the price of the full crash-safe mutation discipline | [`RESULTS.md`](app_perf_mc/RESULTS.md) |
| [`app_perf_l0/`](app_perf_l0) | **flash cost model**: raw `flash_area` timing swept over transfer and erase size. Its output feeds a timing model that turns any `native_sim` run's I/O counters into predicted hardware time, checkable against the part's datasheet | [`RESULTS.md`](app_perf_l0/RESULTS.md) |
| [`app_footprint/`](app_footprint) | **flash footprint**: a Zephyr image on the nRF5340-DK grown one module at a time (flash driver, UBI, blob_db, rootreg, kvhash, logring, kvdb, blobfs), Kconfig toggles as deltas, and `app_cbor_persondb` as the finished app; every byte attributed from the linker map | [`RESULTS.md`](app_footprint/RESULTS.md) |

Which one to reach for:

- **Before building something real** — `app_cbor_persondb`. Its
  [`README.md`](app_cbor_persondb/README.md) is fourteen practices, each naming
  the failure it prevents and pointing at the code that applies it;
  [`DESIGN.md`](app_cbor_persondb/DESIGN.md) carries the decisions behind them.
- **To validate power-loss behaviour on real hardware** — `app_perf_kvdb`. Cut
  power during its modify phase and the next boot classifies the torn state,
  verifies that every key holds *one* of the two allowed values, and heals.
- **When a change moves flash traffic and there is no board on the desk** —
  `app_perf_l0`. The model fitted from one board run turns the operation
  counters every other benchmark prints into predicted seconds on that board; a
  `native_sim` run carrying the target's geometry reproduces the hardware's
  counters exactly ([`app_perf_l0/RESULTS.md`](app_perf_l0/RESULTS.md) §2).

## How it is built

BaltaDB is a stack of layers, each using only the one below it through a
narrow, documented contract:

```
┌──────────────────────────────────────────────────────────────────────┐
│  L3  Interfaces       kvdb · blobfs · settings                       │  what firmware calls:
│                                                                      │  keys, paths, records
├──────────────────────────────────────────────────────────────────────┤
│  L2  Data structures  kvhash · logring · kvlist · kvtree · seq       │  maps, logs, lists,
│                                                                      │  sequences
├──────────────────────────────────────────────────────────────────────┤
│  L1½ Root registry    rootreg                                        │  where each structure
│                                                                      │  starts
├──────────────────────────────────────────────────────────────────────┤
│  L1  Object store     blob_db: stable 64-bit id → blob               │  crash-atomic writes,
│                                                                      │  the always-present core
├──────────────────────────────────────────────────────────────────────┤
│  L0  Flash back end   UBI volume (default) · raw flash partition     │  erase blocks, wear
│                                                                      │  leveling, bad blocks
└──────────────────────────────────────────────────────────────────────┘
```

- **L0** hides the flash: a UBI volume adds wear leveling and bad-block
  handling; a raw partition maps blocks one to one.
- **L1, `blob_db`**, turns the partition into a pool of objects, each with a
  stable 64-bit id that is never reused. Every write, update and delete is
  atomic against power loss.
- **L1½, the root registry**, maps a few compile-time keys to the id where each
  structure starts. It lives at the fixed id 1, which is why nothing has to be
  searched for or rebuilt after a reboot.
- **L2, the data structures**, are made of objects that refer to each other by
  id. Each one commits a change with a single atomic write, so it stays
  consistent across a power cut.
- **L3, the interfaces**, give firmware the vocabulary it wants — string keys,
  file paths — on top of a data structure.

[`doc/architecture.md`](doc/architecture.md) explains the whole design, and
[`doc/principles.md`](doc/principles.md) the rules every layer follows.

## Status and testing

The design in [`doc/`](doc) describes where BaltaDB is going; this table says
what is built today. The implementation documents in
[`doc/impl/`](doc/impl) record what each built part does not do yet.

| Layer | Module | Kconfig | State | Tests |
|---|---|---|---|---|
| L0 | UBI volume | `BLOB_DB_BACKEND_UBI` | implemented (**default**) | `tests/lib/blob_db` and every suite above it |
| L0 | raw partition | `BLOB_DB_BACKEND_FLASH_AREA` | implemented | `tests/lib/blob_db` |
| L1 | `blob_db` | `BLOB_DB` | implemented | `tests/lib/blob_db` (24 scenarios over both back ends), `tests/lib/blob_db_contract` |
| L1 | large objects | `BLOB_DB_LARGE_PAYLOADS` | implemented (opt-in) | `tests/lib/blob_db`, with crash injection |
| L1 | delta updates | `BLOB_DB_DELTA` | implemented (opt-in) | `tests/lib/blob_db`, with crash injection |
| L1 | RAM slot index | `BLOB_DB_SLOT_INDEX` | implemented (opt-in) | `tests/lib/blob_db` and the container, kvdb and blobfs suites, every answer cross-checked |
| L1 | background maintenance, shell, inspection | `BLOB_DB_MAINT_WORK`, `BLOB_DB_SHELL`, `BLOB_DB_INSPECT` | implemented (opt-in) | `tests/lib/blob_db` |
| L1½ | `rootreg` | `BLOB_ROOTREG` | implemented | `tests/lib/rootreg` |
| L2 | `kvhash` — hash map | `BLOB_CONTAINER_KVHASH` | implemented | `tests/lib/containers`, `tests/lib/kvdb` |
| L2 | `logring` — bounded log | `BLOB_CONTAINER_LOGRING` | implemented | `tests/lib/containers/logring` |
| L2 | `kvlist` · `kvtree` · `seq` | `BLOB_CONTAINER_*` | designed, not built | — |
| L3 | `kvdb` | `BLOBDB_KVDB` | implemented (kvhash back end) | `tests/lib/kvdb` |
| L3 | `blobfs` | `BLOBDB_BLOBFS` | implemented | `tests/lib/blobfs`, with Zephyr's file-system conformance tests |
| L3 | `settings` back end | — | designed, not built | — |

`tests/lib/blob_db_contract` proves that the `blob_db` contract is enough to
build crash-safe data structures on: two reference structures, a map and a
doubly linked list, built on nothing but that contract and tested with a power
cut at every step ([`doc/layers/l1_model_container.md`](doc/layers/l1_model_container.md)).

All suites run on `native_sim`:

```shell
west twister -T baltadb -p native_sim -v --inline-logs   # tests + samples + app builds
west twister -T baltadb/tests -p native_sim              # tests only
west twister -T baltadb/samples -p native_sim            # samples only
```

The samples are not only built but *run*: each one's console narration is
checked against the output it documents, so a sample cannot drift from the API
it shows.

This is what CI runs ([`build.yml`](.github/workflows/build.yml)), plus an app
build on the raw-partition back end. On pull requests and on `main` it also
cross-builds for ARM: the demo on both back ends and with `kvdb`,
`samples/kvhash`, `app_perf_blob_db`, `app_perf_l0`, `app_diag`, and
`app_cbor_persondb` (both frontends for the nRF5340 DK, the benchmark frontend
also for the nRF52840 DK and the XIAO) — so the
binaries that produce the hardware numbers cannot rot between runs on real
hardware.

[`app_cbor_persondb/FINDINGS.md`](app_cbor_persondb/FINDINGS.md) shows BaltaDB
from the other side: a register of every limitation the application ran into
while building a real dataset, each with the measurement behind it, marked
`closed` rather than deleted once `main` fixes it.

## Documentation

Published at **<https://wmilek.github.io/baltadb/>**: the design documents,
and the [API reference](https://wmilek.github.io/baltadb/doxygen/) generated by
Doxygen from the public headers in [`include/app/lib/`](include/app/lib).

The design documents in [`doc/`](doc) are split by intent: `doc/layers/` holds
the **contracts** — what each layer provides and what the layer above may rely
on — and `doc/impl/` holds the **implementation designs** — how each part is
built today, and what it does not do yet.

| Document | Contents |
|---|---|
| [`doc/architecture.md`](doc/architecture.md) | the whole design: layers, boundaries, composition |
| [`doc/principles.md`](doc/principles.md) | the design principles (P1–P9) every layer follows |
| [`doc/application_model.md`](doc/application_model.md) | building an application: recommendations for its own data model |
| [`doc/layers/l0_flash.md`](doc/layers/l0_flash.md) | L0 — the flash back-end contract |
| [`doc/layers/l1_blob_db.md`](doc/layers/l1_blob_db.md) | L1 — the `blob_db` contract |
| [`doc/layers/l1_model_container.md`](doc/layers/l1_model_container.md) | L1 — a reference map that proves the contract is sufficient |
| [`doc/layers/l1_model_container_list.md`](doc/layers/l1_model_container_list.md) | L1 — a reference doubly linked list |
| [`doc/layers/l1_root_registry.md`](doc/layers/l1_root_registry.md) | L1½ — the root registry |
| [`doc/layers/l2_containers.md`](doc/layers/l2_containers.md) | L2 — the data structures |
| [`doc/layers/l3_interfaces.md`](doc/layers/l3_interfaces.md) | L3 — the interfaces: kvdb, blobfs, settings |
| [`doc/impl/l0_backends.md`](doc/impl/l0_backends.md) | how the UBI and raw-partition back ends are built |
| [`doc/impl/l1_bucketlog.md`](doc/impl/l1_bucketlog.md) | how `blob_db` is built: the bucket log, its on-flash format, crash recovery |
| [`doc/impl/l2_kvhash.md`](doc/impl/l2_kvhash.md) | how `kvhash` is built |
| [`doc/impl/l2_logring.md`](doc/impl/l2_logring.md) | how `logring` is built |
| [`doc/impl/l2_seq.md`](doc/impl/l2_seq.md) | how `seq` will be built |
| [`doc/tools/blob_db_export.md`](doc/tools/blob_db_export.md) | the export / import format and its host script |
| [`doc/proposals/`](doc/proposals) | change proposals: how the design got here; each states its status |
| [`doc/reviews/`](doc/reviews) | dated reviews of the documentation and their findings |

To build the documentation locally:

```shell
cd doc
pip install -r requirements.txt
doxygen        # API reference  -> _build_doxygen/
make html      # design docs    -> _build_sphinx/
```

Use the same Doxygen version as [CI](.github/workflows/docs.yml); the
Documentation workflow publishes both outputs together.

## Repository layout

```
lib/
  blob_db/            L1  object store (+ UBI and raw-partition back ends, shell)
  rootreg/            L1½ root registry
  containers/         L2  kvhash, logring (+ kvlist / kvtree / seq skeletons)
  kvdb/  blobfs/      L3  interfaces (blobfs + its Zephyr VFS driver)
include/app/lib/      public headers — blob_db.h (+ blob_db_ubi / _inspect /
                      _iostats / _test) · rootreg.h · kvdb.h · blobfs.h
                      · blobfs_fs.h
                      · containers/{shape_map,shape_seq,kvhash,logring}.h
samples/              API samples — the smallest complete program per API
app/                  blob_db demo application
app_cbor_persondb/    worked example and probe (README · DESIGN · FINDINGS · RESULTS)
app_diag/             diagnostics shell, on the device and on images
app_perf*/            benchmarks (+ hardware reference RESULTS.md);
                      app_perf_l0/ also carries the flash timing model
app_footprint/        flash footprint by module and Kconfig option
tests/lib/            test suites: blob_db · blob_db_contract · rootreg
                      · containers · kvdb · blobfs
tests/support/        shared test shims (crash injection)
scripts/              blob_db_export.py (+ west extension and runner examples)
doc/                  design documents; Sphinx and Doxygen setup
boards/  drivers/  dts/   out-of-tree boards, drivers and devicetree bindings
```

The repository started from the [Zephyr example application][example_app] and
still carries its scaffolding — the `blink` and `example_sensor` drivers, the
`custom` library and its test, the `custom_plank` board, the `nucleo_f302r8`
overlay, and the example west extension and runner. They are not part of
BaltaDB and serve as references for out-of-tree Zephyr structure.

[example_app]: https://github.com/zephyrproject-rtos/example-application

## Zephyr version

The manifest tracks Zephyr `main`. The UBI layer is pinned to the
[zephyr-ubi][ubi] `v0.1.3` release, which targets Zephyr 4.4; the back end in
`lib/blob_db/blob_db_store_ubi.c` is written against that release's API and
on-flash format.

## License

Apache-2.0 — see [LICENSE](LICENSE).
