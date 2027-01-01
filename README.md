# BaltaDB

<a href="https://github.com/wmilek/baltadb/actions/workflows/build.yml?query=branch%3Amain">
  <img alt="Build" src="https://github.com/wmilek/baltadb/actions/workflows/build.yml/badge.svg?branch=main">
</a>
<a href="https://github.com/wmilek/baltadb/actions/workflows/docs.yml?query=branch%3Amain">
  <img alt="Documentation build" src="https://github.com/wmilek/baltadb/actions/workflows/docs.yml/badge.svg?branch=main">
</a>
<a href="https://wmilek.github.io/baltadb/documentation.html">
  <img alt="Documentation" src="https://img.shields.io/badge/documentation-3D578C?logo=sphinx&logoColor=white">
</a>
<a href="https://wmilek.github.io/baltadb/doxygen">
  <img alt="API Documentation" src="https://img.shields.io/badge/API-documentation-3D578C?logo=c&logoColor=white">
</a>

**An embedded database system for [Zephyr](https://github.com/zephyrproject-rtos/zephyr).**

## The problem

Every embedded project has problems with persistent flash storage, and they
are serious ones: stored data is the only part of the firmware that must
survive a software update.

1. **NOR flash is a peculiar medium.** It erases only in large blocks, a write
   can only turn bits from 1 to 0, an erase is slow and blocks, and every block
   wears out.
2. **Fixed partitions stay fixed.** Each kind of data gets a region sized at
   design time; a busy region wears out first, and resizing one after shipping
   means a migration.
3. **Security comes late** in the project, and is added in a doubtful way.
4. **There is no plan for migration.** Nobody thinks about moving from format A
   to format B until the devices are already in the field.

## The solution

BaltaDB is a complete database system — storage engine, catalog, data
structures and access interfaces — scaled down to run on a microcontroller.
What it leaves out is what a small device does not need: no SQL to parse and
plan, no index rebuilt at boot, no heap that grows with the data.

Instead of tables and queries, you describe your data as persistent objects and
data structures, the way you would model it in RAM — a hash map of records, a
log of events, an object that refers to others — and BaltaDB makes it
persistent:

```
  your interface   persondb · sensdb · kvdb · blobfs …       keys, records, files
 ──────────────────────────────────────────────────────────────────────────────
  data structures  kvhash (hash map) · logring (bounded log)  built of objects
 ──────────────────────────────────────────────────────────────────────────────
  root registry    where each application's data starts       found at boot
 ──────────────────────────────────────────────────────────────────────────────
  object store     blob_db: permanent 64-bit id → object       atomic changes
 ──────────────────────────────────────────────────────────────────────────────
  flash            UBI volume (wear leveling) · raw partition
```

How it answers the four problems:

1. **Flash.** A wear-leveled UBI volume handles erase blocks, wear and bad
   blocks, and every change to an object is atomic against power loss: a power
   cut leaves the old version or the new one, never a mix.
2. **Partitions.** All data lives in one shared pool. Data structures grow and
   shrink inside it, instead of in regions fixed at design time.
3. **Security.** UBI authenticates its metadata with a key from PSA Crypto; a
   product provisions its own (`CONFIG_BLOB_DB_KEY_APP`). The data itself can
   be authenticated (`CONFIG_BLOB_DB_PROTECT_AUTH`) or encrypted and
   authenticated (`CONFIG_BLOB_DB_PROTECT_AEAD`) on either backend.
4. **Migration.** Each application keeps one versioned superblock that refers
   to all its data structures. Newer firmware adds structures to it; older
   firmware refuses a store it does not understand and writes nothing.

Ready-made interfaces cover the common cases: **`kvdb`**, named key-value
stores, and **`blobfs`**, files and directories mountable through Zephyr's
`fs_*` API. Shell commands, a diagnostics firmware, an export / import tool,
benchmarks on real boards and a footprint breakdown come with it.

BaltaDB is in active development: tested on `native_sim`, built and measured on
nRF5340, nRF52840 and XIAO nRF52840 boards, not yet shipped in a product, and
its on-flash format can still change.

## Basic usage

An application builds its own small interface on the data structures, so the
rest of the firmware speaks its own language — sensors and events here,
persons and cards in [`app_cbor_persondb`](app_cbor_persondb) — and never sees
blob ids or hash keys.

```c
/* sensdb.c: the only file that knows about BaltaDB */
#include <app/lib/blob_db.h>
#include <app/lib/rootreg.h>
#include <app/lib/containers/kvhash.h>
#include <app/lib/containers/logring.h>
#include "sensdb.h"   /* struct sensor, and the functions below */

#define SENSDB_KEY  ROOTREG_KEY('SENS', 0)   /* this application's registry entry */
#define SB_VERSION  1

struct superblock {          /* refers to every structure the application uses */
	uint32_t version;
	uint64_t sensors;        /* kvhash: sensor id -> configuration */
	uint64_t events;         /* logring: the newest events, oldest evicted */
};

static struct superblock sb;
static logring_t events;

int sensdb_open(void)
{
	uint64_t sb_id;
	int rc;

	rc = blob_db_mount();
	if (rc != 0 && rc != -EALREADY) {
		return rc;
	}
	rc = rootreg_init();
	if (rc == 0) {
		rc = rootreg_get_or_create(SENSDB_KEY, &sb_id);
	}
	if (rc != 0) {
		return rc;
	}

	rc = blob_db_get(sb_id, &sb, sizeof(sb), NULL);
	if (rc == -ENOENT) {
		/* First boot: build the structures, then write the superblock
		 * last. That one write commits the whole store. */
		const struct map_config cfg = {
			.expected_entries = 200,
			.typical_entry_bytes = 24,
			.max_entry_bytes = 24,
		};
		const struct logring_cfg log_cfg = { .capacity_bytes = 64 * 1024 };

		sb.version = SB_VERSION;
		sb.sensors = blob_db_alloc_id();
		if (sb.sensors == BLOB_DB_INVALID_ID) {
			return -EIO;
		}
		rc = kvhash_map_ops.create(sb.sensors, &cfg);
		if (rc == 0) {
			rc = logring_create(&log_cfg, &sb.events);
		}
		if (rc == 0) {
			rc = blob_db_update(sb_id, &sb, sizeof(sb));
		}
	} else if (rc == 0 && sb.version != SB_VERSION) {
		rc = -ENOTSUP;   /* written by other firmware: leave it untouched */
	}
	if (rc != 0) {
		return rc;
	}
	return logring_open(sb.events, &events);
}

int sensdb_sensor_put(uint32_t id, const struct sensor *s)
{
	return kvhash_map_ops.set(sb.sensors, &id, sizeof(id), s, sizeof(*s));
}

int sensdb_sensor_get(uint32_t id, struct sensor *s)
{
	return kvhash_map_ops.get(sb.sensors, &id, sizeof(id), s, sizeof(*s), NULL);
}

int sensdb_event_add(const void *ev, size_t len)
{
	return logring_append(&events, ev, len, NULL);
}
```

Every call returns 0 or a negative errno, and every `set` and `append` is
durable and atomic when it returns. After a reboot, `sensdb_open()` finds the
same data through one registry entry, in a few bounded reads. A real
application also stores its superblock in the
[recommended CBOR layout](doc/application_model.md#21-the-table-directory),
which lets the diagnostics firmware list the application and delete it, and
handles a power cut during the first build; `app_cbor_persondb` does both, and
[`doc/application_model.md`](doc/application_model.md) explains how to plan
upgrades and downgrades.

Enable what the code uses, and give BaltaDB a flash partition with the
devicetree node label `storage_partition`:

```
CONFIG_BLOB_DB=y
CONFIG_BLOB_ROOTREG=y
CONFIG_BLOB_CONTAINER_KVHASH=y
CONFIG_BLOB_CONTAINER_LOGRING=y
```

For a flat settings store you need no data model of your own: `kvdb`
(`CONFIG_BLOBDB_KVDB=y`) brings one. Mount the store, then open and set:

```c
kvdb_t db;

blob_db_mount();
rootreg_init();

kvdb_open(&db, "config", NULL);
kvdb_set(&db, "wifi.ssid", "home", 4);
```

## Getting started

With a [Zephyr development environment](https://docs.zephyrproject.org/latest/getting_started/index.html)
installed:

```shell
west init -m https://github.com/wmilek/baltadb --mr main my-workspace
cd my-workspace
west update
west build -b native_sim baltadb/app
./build/zephyr/zephyr.exe --flash=/tmp/blob.bin   # run again: the counter advances
```

Then read, in this order:

| Where | What |
|---|---|
| [`samples/`](samples) | the smallest complete program per API |
| [`app_cbor_persondb/`](app_cbor_persondb) | a real application on BaltaDB: fourteen practices, each with the failure it prevents |
| [`doc/application_model.md`](doc/application_model.md) | how to design your own data model |
| <https://wmilek.github.io/baltadb/documentation.html> | the design documents, and the [API reference](https://wmilek.github.io/baltadb/doxygen/) |
| [`doc/architecture.md`](doc/architecture.md) | the whole design, with a map of every document |

The benchmarks (`app_perf_*`, each with hardware results in `RESULTS.md`), the
footprint breakdown (`app_footprint`) and the diagnostics shell (`app_diag`)
each have a README of their own. Every module is selected by its own Kconfig
symbol, so a disabled one costs no flash and no RAM; the options are described
in each `Kconfig` file. The tests run with
`west twister -T baltadb -p native_sim`.

## Contributing

Do you have a Zephyr board? Run BaltaDB on it, cut the power, and send us the
log. [The contributing page](https://wmilek.github.io/baltadb/contributing.html)
explains how, and lists other ways to help. First-time contributors are welcome.

## License

Apache-2.0 — see [LICENSE](LICENSE).
