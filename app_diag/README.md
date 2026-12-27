# app_diag — BaltaDB diagnostics

A firmware for looking inside a BaltaDB store: what the partition holds, which
objects are live, what structure each one is, and whether the store mounts. It
lists the applications installed in a store and can delete one, and it is how a
store's content is taken off a device, examined and put back.

This README is the complete reference: every command, every workflow, the
limits. For an introduction to what kinds of diagnostics it makes possible,
read [the manual page](https://wmilek.github.io/baltadb/tools/app_diag.html)
(source: [`doc/tools/app_diag.md`](../doc/tools/app_diag.md)).

## Three ways to use it

1. **An interactive shell on the device.** Flash `app_diag` in place of the
   product firmware, open the board's console, and type commands: mount the
   store, look at its buckets, objects and structures, maintain or format it
   ([how](#1-an-interactive-shell-on-the-device)).
2. **The device, with a host script for the bigger jobs.** The device prints;
   `scripts/blob_db_export.py` on the host collects a console capture, checks
   it, unpacks every object into files, and turns them back into commands that
   restore the store on a device or in an image
   ([how](#2-the-device-with-the-host-script)).
3. **The same build on `native_sim`, on dumps.** Built for the host, the very
   same firmware opens a partition image as its flash, so a dump taken from a
   device is examined, exported or restored on a PC with the same commands
   ([how](#3-the-same-build-on-native_sim-on-dumps)).

```
        ON THE DEVICE                                  ON THE HOST
 ┌─────────────────────────────┐              ┌──────────────────────────────────┐
 │ app_diag firmware           │  L0: raw     │ app_diag built for native_sim    │
 │ nRF5340-DK · nRF54L15-DK    │  image       │ the same shell, on an image file │
 │                             │ ───────────► │   ./zephyr.exe --kvdb=image.bin  │
 │ shell on the console,       │              │                                  │
 │ working on the live store   │  L1: export  │ scripts/blob_db_export.py        │
 │                             │  capture     │ checks and unpacks an export     │
 │                             │ ───────────► │ capture, and turns it back into  │
 │                             │ ◄─────────── │ import commands for either shell │
 │                             │  import lines│                                  │
 └─────────────────────────────┘              └──────────────────────────────────┘
```

Both shells run the same code, so every command below works in both places,
and the host reads the format with the library that wrote it: there is no
second implementation of the format to drift from the first. The plan this is
the first step of is
[the kvdb tools proposal](../doc/proposals/2026-11-02-kvdb-tools.md).

## Dumps at three levels

The levels are the layers of [the architecture](../doc/architecture.md): L0 the
flash back end, L1 `blob_db`, L1½ the root registry, L2 the data structures,
L3 the interfaces and an application's own data model.

| Level | What it holds | How to take it | What it is good for |
|---|---|---|---|
| **L0 — the partition** | every byte of the storage partition: UBI or the raw layout, live data, garbage, the master sectors | read the partition range with a debug probe (`flash read` on the shell is the slow fallback) | byte-exact post-mortem: the image opens unchanged in the `native_sim` build, which can then mount it, inspect it or export it. Only a build with the same geometry and format reads it |
| **L1 — the objects** | every live `blob_db` object with its id, and `next_id`: no layout, no garbage | `blob_db export`, collected by the host script | moving content: checked line by line, unpacked into files, edited, and restored with every id kept, into another geometry, the other back end or a later format |
| **L1½–L3 — the structures** | what the objects mean: the root registry, kvdb and blobfs stores, application superblocks, hash maps and their buckets, logs and their entries | `diag roots`, `diag scan`, `diag show <id>` | reading the data as the application sees it, and spotting a structure that is unbound, suspect or written by older firmware. A decoded view: it is read, not restored |

## Commands

The last column says whether a command can change the store. Commands from
`blob_db` other than `mount`, `format` and `iostats` answer
`blob_db not mounted` until the store is mounted ([below](#nothing-mounts-on-its-own)).

### `blob_db`: inspect the object store

From `lib/blob_db/blob_db_shell.c` (`CONFIG_BLOB_DB_SHELL`).

| Command | What it does | Writes |
|---|---|---|
| `blob_db info` | the format, the geometry (partition, sectors, buckets, slots), the active master, feature flags and the next id; reads no flash | no |
| `blob_db stats [top_n]` | occupancy of the whole store and how full the buckets are; lists the `top_n` fullest (default 5) | no |
| `blob_db buckets [first [count]]` | per-bucket occupancy table, never-used buckets skipped | no |
| `blob_db bucket <bid>` | one bucket slot by slot | no |
| `blob_db id <id>` | where an id lives: its bucket, its state and its slot history | no |
| `blob_db dump <id> [max_bytes]` | hex dump of an object's payload (default 256 bytes) | no |
| `blob_db iostats [reset]` | flash read, write and erase counters, in operations and bytes; `reset` clears them | no |
| `blob_db maintain [budget]` | without a budget, only reports whether maintenance is waiting; with one, runs up to that many steps now, ahead of the writes that would need them | with a budget: erases |

### `blob_db`: mount, format, export and import

`mount`, `unmount`, `format` and `import` need `CONFIG_BLOB_DB_SHELL_ADMIN`,
which `app_diag` enables and a product build should not.

| Command | What it does | Writes |
|---|---|---|
| `blob_db mount` | mounts the store; refuses, without writing, a format or geometry this build does not read | may: it finishes an interrupted compaction and formats a blank partition |
| `blob_db unmount` | unmounts the store | no |
| `blob_db format yes` | erases the partition and starts an empty store, left mounted; without `yes` it does nothing | **destroys every object** |
| `blob_db export` | prints every live object as checksummed text lines (`%BDB1 …`) | no |
| `blob_db export <id>` | prints one object | no |
| `blob_db export <id> <off> <len>` | prints the data lines of one range again, to resend a damaged line | no |
| `blob_db import <line>` | restores one line of `export` output into a freshly formatted store, keeping every id and `next_id`; answers `A` (accepted) or `N` (refused). Without a line: progress | binds objects |

The line format, the replies and the limits are in
[the export / import line format](../doc/tools/blob_db_export.md).

### `diag`: recognise the structures

From `app_diag/src/diag_*.c` (`CONFIG_APP_DIAG_STRUCT`). `blob_db` stores ids
and bytes; `diag` tells from the bytes what each object is. All of these only
read.

| Command | What it does |
|---|---|
| `diag scan` | classifies every live object; lists the structure heads, anything suspect and what the registry points at, then a count and byte total per type and variant |
| `diag scan -a` | the same, listing every object |
| `diag roots` | the root registry (id 1), each root, and what each root points at |
| `diag show <id>` | one object decoded in full, every id it references included |
| `diag show <id> <type>` | the object decoded as `<type>`, whatever it looks like: a bucket or a log entry carries no magic |
| `diag formats` | the types, and the past variants of each, that this build knows; needs no mount |

### `diag app`: the installed applications

From `app_diag/src/diag_apps.c` (`CONFIG_APP_DIAG_STRUCT`; `delete` also needs
`CONFIG_APP_DIAG_APP_DELETE`, on by default). They work on every application,
from this repository or any other, that registers one superblock in the
[recommended layout](../doc/application_model.md#21-the-table-directory).
Nothing has to be added here for a new one.

| Command | What it does | Writes |
|---|---|---|
| `diag app list` | the applications: registry key, superblock id, version, number of containers; then the registry entries that are something else | no |
| `diag app show <app>` | the L2 containers of one application: table id, class, schema, and what is at each root | no |
| `diag app delete <app>` | checks that the application can be deleted | no |
| `diag app delete <app> yes` | destroys its containers, then deletes the superblock and the registry entry | **deletes the application** |

`<app>` is the registry key: `SENS` (instance 0), `SENS/1`, the form the
listing prints (`'SENS'/0x00000000`), or the whole 64-bit key as a number.

```
kvdb:~$ diag app list
application                  superblock version containers
'SENS'/0x00000000            30         2       2
'APPX'/0x00000001            80         7       3

registered, but not by the recommended superblock:
'BFS1'/0x00000000 blobfs     20     blobfs   v2 dirs (2026-10)       66  dir_root=21
kvdb:~$ diag app show APPX/1
'APPX'/0x00000001: superblock 80, version 7, 3 containers
table   class     schema  id     type     variant                len  fields
1       required  1       81     kvhash   v3 spill (2026-10)      32  n=3 depth=1 bound=2
5       preserve  2       86     logring  chain v1 (2026-10)      56  epoch=00001234 count=2 head=87
9       derived   1       90     kvhash   v3 spill (2026-10)      24  n=2 depth=1 bound=0
kvdb:~$ diag app delete APPX/1 yes
...
table 1: container 81 destroyed
table 5: container 86 destroyed
table 9: container 90 destroyed
deleted 'APPX'/0x00000001
```

What it refuses, and what a power cut leaves, is in
[the reference](#deleting-an-application).

### Zephyr commands included

| Command | What it does | Writes |
|---|---|---|
| `flash read [<device>] <addr> [<count>]` | reads raw bytes, mounted or not | no |
| `flash page_info [<device>] <addr>` | the erase page that holds an address | no |
| `flash write` · `erase` · `copy` · `load` · `test` | raw writes and erases, bypassing the store | **yes** |
| `kernel reboot cold` · `warm` | reboots; to the store it is a power cut between two operations | no |
| `kernel …` · `device list` | threads, stacks, uptime; the devices and their state | no |
| `log enable <level> <module>` | changes a module's log level at run time, e.g. `log enable inf blob_db` | no |

The store's flash device is named `flash-controller@80000000` on `native_sim`;
on a board, `device list` shows it.

### Host script: `scripts/blob_db_export.py`

| Command | What it does |
|---|---|
| `verify LOG...` | checks a capture: drops lines whose CRC fails, reports what is missing, and prints the `blob_db export <id> <off> <len>` commands that fetch it again |
| `extract LOG... -o DIR` | writes every object to `DIR/<id>.bin`, with `DIR/manifest.json` |
| `pack DIR` | makes a dump from such a directory, edited or made by hand, to stdout |
| `commands [--format] LOG...` or `DIR` | the `blob_db import` lines that restore the dump, to feed to a shell; `--format` starts with `blob_db format yes` |

Several captures are merged, so the output of resend commands can be passed
after the original capture; `-` reads stdin.

## Nothing mounts on its own

`blob_db_mount()` is not read-only. It finishes an interrupted compaction,
formats a partition whose master sectors both read as erased, and on UBI
attaches or formats the volume. Any of those could destroy the state a
diagnostic session was opened to look at, so nothing mounts until you ask:

- `main()` mounts only with `CONFIG_APP_DIAG_MOUNT_AT_BOOT=y` (default `n`).
  Otherwise `blob_db mount`, or `blob_db format yes`, does it.
- `CONFIG_BLOB_DB_AUTOFORMAT_ON_CORRUPT=n` and `CONFIG_BLOB_DB_MAINT_WORK=n`
  are pinned in `prj.conf`.
- blobfs is not built, so its file system cannot mount the store either.

Until then the partition is reached only through the `flash` commands, and on
`native_sim` a session without a mount leaves the image byte-identical.

When `blob_db mount` refuses, it writes nothing. `-ENOTSUP` means a format or
geometry this build does not read; `-EIO` means a flash error, or no usable
master on a partition that is not blank. The reply lists what each refusal
can mean and the remedy, and the log line above it says which one happened.

## 1. An interactive shell on the device

Build for the board, flash it, and open the board's console.

```bash
west build -b nrf5340dk/nrf5340/cpuapp -d build/diag_dk baltadb/app_diag
west flash -d build/diag_dk
```

- **nRF5340-DK:** the shell is on the console UART. The storage partition is
  the first 8 MB of the external MX25R64 on QSPI.
- **nRF54L15-DK** (`-b nrf54l15dk/nrf54l15/cpuapp`): the shell is on the first
  VCOM. The storage partition is the whole MX25R64 (8 MB, 64 KB erase blocks),
  which on this board is on SPI00, so its write block is 1 B. An image from
  this board does not open in the nRF5340-DK build or the default `native_sim`
  build, nor the other way round. The SoC's internal `storage_partition` is
  removed, so `storage` names the external part only.

A session starts unmounted. Mount, then look from the bottom up:

| Type | To see |
|---|---|
| `blob_db mount` | mount the store (nothing is mounted before) |
| `blob_db info` · `blob_db stats` | L1: the format, the geometry, and how full the store and its buckets are |
| `diag roots` | L1½–L3: what the root registry points at, and what that is |
| `diag show <id>` | one object, decoded |
| `blob_db dump <id>` | the same object's raw bytes |

```
kvdb:~$ diag roots
1      rootreg  v1                      56  entries=3

'KVDB'/0x68067b08 kvdb
  2      kvdb     v1                      32  name="settings" backend=hash map=3
    struct_root 3      kvhash   v3 spill (2026-10)      72  n=8 depth=1 bound=3

'BFS1'/0x00000000 blobfs
  8      blobfs   v2 dirs (2026-10)       66  dir_root=9
    dir_root    9      kvhash   v3 spill (2026-10)      72  n=8 depth=1 bound=2
kvdb:~$ diag show 6 kvbucket
6      kvbucket                         20  entries=1 spilled=1 [shape]
  [0] "wifi.psk" = spilled 100 B -> 5
```

## 2. The device with the host script

The device prints an L1 dump on its console; the host script does the rest.

**Take the content off.** Log the console to a file with any serial terminal,
for example `picocom -b 115200 --logfile dump.log /dev/ttyACM0`, and type:

```
kvdb:~$ blob_db mount
kvdb:~$ blob_db export
```

**Check it, and fetch again what was damaged.** Each line carries its own
CRC, so log output printed between or inside the lines does no harm: `verify`
drops a damaged line and prints the command that sends its data again.

```bash
python3 baltadb/scripts/blob_db_export.py verify dump.log
# prints, for example:
#   1 lines failed their CRC and were dropped
#   problem: id 41: bytes 64..95 missing
#   resend with:
#     blob_db export 41 64 32
```

Type the commands it lists in a session logged to `resend.log`, then pass
both captures; they are merged:

```bash
python3 baltadb/scripts/blob_db_export.py verify dump.log resend.log
```

**Unpack the objects** into `store/<id>.bin` and `store/manifest.json`, to read,
compare or edit them:

```bash
python3 baltadb/scripts/blob_db_export.py extract dump.log resend.log -o store/
```

**Put it back.** `commands` turns a capture, or a directory edited or made by
hand, into `blob_db import` lines; `--format` starts with `blob_db format yes`:

```bash
python3 baltadb/scripts/blob_db_export.py commands --format store/ > restore.txt
```

On a device, send the lines in `restore.txt` one at a time, each after the
previous reply (`A` accepted, `N` refused): the shell has no flow control on
its input, and the script does not drive a serial console yet. A device build
stages one slot's payload per object by default
(`CONFIG_BLOB_DB_SHELL_IMPORT_BUF_SIZE`). Into an image on the host, restoring
is a pipe (next section).

## 3. The same build on `native_sim`, on dumps

```bash
west build -b native_sim -d build/diag baltadb/app_diag
./build/diag/zephyr/zephyr.exe --kvdb=storage.bin
```

- Always pass `--kvdb=<image>`; without it the store uses `flash1.bin` in the
  current directory. A file that does not exist is created and erased (8 MB
  of `0xff`). `--kvdb_in_ram` works on a blank in-RAM device and writes no
  file.
- The shell is on the terminal, so commands can be piped in, and
  `-stop_at=<seconds>` ends the run.
- `kernel reboot cold` re-runs the tool with the same arguments, so the image
  carries across it; each reboot starts the run, and `-stop_at`, from zero.
- Mounting may write to the image: copy it first if it must stay as it was.
- In this build the store's flash device is `flash-controller@80000000`, for
  the `flash` commands.

**An L0 image from a device.** A raw dump of the nRF5340-DK's partition range
opens unchanged. Look at it before mounting, then mount and go up the levels:

```bash
printf 'flash read flash-controller@80000000 0 32\n' | \
  ./build/diag/zephyr/zephyr.exe --kvdb=device.bin -stop_at=2
cp device.bin work.bin
printf 'blob_db mount\nblob_db info\ndiag roots\ndiag scan\n' | \
  ./build/diag/zephyr/zephyr.exe --kvdb=work.bin -stop_at=2
```

**From L0 to L1.** Export the objects of an image, then check and unpack them
with the script, as in the previous section:

```bash
printf 'blob_db mount\nblob_db export\n' | \
  ./build/diag/zephyr/zephyr.exe --kvdb=work.bin -stop_at=10 > dump.log
python3 baltadb/scripts/blob_db_export.py extract dump.log -o store/
```

**From L1 back to an image.** Restore a capture or a directory into a new
image; `-no-rt` runs the simulation as fast as the host can:

```bash
python3 baltadb/scripts/blob_db_export.py commands --format store/ | \
  ./build/diag/zephyr/zephyr.exe --kvdb=restored.bin -no-rt -stop_at=600
```

A dump holds objects, not sectors, so the restoring build may differ from the
one that exported: another geometry, the other back end, a later format. The
host build stages objects of up to 128 KB. An image made this way can be
programmed back to a board with the same geometry.

## The build must match the image

Geometry and format are compiled in, so a build reads only an image written
by firmware with the same:

- **geometry:** 8 MB storage partition, 64 KB erase blocks, 4 B write
  alignment — the nRF5340-DK's MX25R64 partition, the same overlay as
  `app_perf_blob_db`;
- **back end:** UBI, with the built-in key; a store sealed with
  `CONFIG_BLOB_DB_UBI_KEY_APP` cannot be attached without that key;
- **format options:** `CONFIG_BLOB_DB_LARGE_PAYLOADS` and
  `CONFIG_BLOB_DB_MAX_PAYLOAD_LEN`. The default payload cap is 256; for
  firmware that formats with a larger one, match it, e.g.
  `-DCONFIG_BLOB_DB_MAX_PAYLOAD_LEN=16384`.

Pass any of these as `-D` options to match another firmware. A mismatch is
refused at mount, without writing.

The partition is part of it: for firmware that lays its store out differently,
in this repository or another, build for the same board and add that firmware's
partition with `-DEXTRA_DTC_OVERLAY_FILE=<overlay>`. The overlay removes
`&storage_partition` and defines it again.

With 16 KB payloads the nRF54L15-DK build fills about 94 % of the RAM; 76 %
with `-DCONFIG_APP_DIAG_APP_DELETE=n`.

## Reference

### What `diag` recognises

It knows the variants earlier firmware wrote too, so an old image is named and
decoded as well:

| Type | Recognised by | Variants |
|---|---|---|
| `rootreg` | `RREG` | v1 |
| `kvdb` | `KVDB`, 32 bytes | v1 |
| `blobfs` | `BFS1` | v1 bare (16 B, 2026-08) · v1 with rename intent (2026-09) · v2 directories (2026-10); packed since 2026-11, padded to the writer's u64 alignment (4 or 8) before |
| `superblk` | CBOR map with a version and a table directory ([layout](../doc/application_model.md#21-the-table-directory)) | any application's |
| `kvhash` | `KVHA`, or `KVHD` mid-destroy | v1 one level (2026-07) · v2 depth (2026-08) · v3 spill (2026-10) |
| `logring` | `CLOG` | ring v1, the whole log inline (2026-07) · chain v1 root (2026-10) |
| `kvbucket` | layout only | kvhash bucket, inline or spilled entries; blobfs dirents and CBOR values shown as such |
| `logentry` | layout only | logring chain entry |
| `cbor` | one well-formed CBOR array or map | e.g. a spilled record, or a superblock in a layout of its own |

Each verdict is a guess from bytes. A magic whose length checks agree is a
strong one; a type without a magic is marked `[shape]`, and a magic whose other
fields disagree is marked `[suspect: ...]`. A file body or a spilled value can
hold any bytes, another structure's magic included; spilled keys and values and
file bodies have no layout to recognise and count as `unknown`.

These are the formats of BaltaDB's own libraries and the one layout recommended
to applications. No application's own format is among them, the example ones in
this repository included, so `diag` shows every application alike: its registry
key, the version and tables in its superblock, and the superblock's other fields
as raw CBOR.

`scan` and `roots` report a registered root, or a field of one, that names no
object as `unbound`. That is normal for a structure created lazily, or one a
crash interrupted before its first bind. Telling a leaked object from a live
one needs the whole reference graph, which is step 4 of the
[tools plan](../doc/proposals/2026-11-02-kvdb-tools.md).

Apart from `diag app delete`, the commands use only `blob_db_size()`,
`blob_db_read()` and the inspect API.
An object is read into one buffer of `CONFIG_APP_DIAG_BUF_SIZE` bytes (default:
one payload); a larger one is judged by its first bytes.

The formats are copied into `src/diag_decode.c`, with the commit each layout
comes from; the libraries carry no diagnostic code. When a library changes a
format, add the new variant there and keep the old one. Do not add an
application's format, or a name for its registry key: what a tool should know
about an application belongs in the recommended superblock.
`pytest/diag_fixtures.py` builds an object of each, which `app.diag.structs`
imports and checks.

### Deleting an application

**What is refused.** The whole application is checked before anything is
released, and one container that cannot go keeps all of them:

- the registry entry is not a recommended superblock: a `kvdb` instance,
  blobfs, a container registered on its own, an application whose superblock
  has a layout of its own;
- a table names something other than a kvhash map or a logring chain, such as a
  container type of the application's own, or a format today's libraries do not
  read (a kvhash v1 map, an inline logring);
- a container, or the superblock itself, is also reached from another registry
  entry, or is listed twice;
- the store references more than this build tracks, in any application:
  `CONFIG_APP_DIAG_TABLES_MAX` containers in one (default 32),
  `CONFIG_APP_DIAG_HINTS_MAX` references in all (default 64). It could not
  tell whether a container is shared.

The formats this tool carries only pick the library. The library then has to
accept the root, and its own `destroy` does the releasing.

**Power cuts.** The containers go first, then the superblock, then the registry
entry. A delete that was cut short is finished by running it again, and
`diag app show` tells what is left. A log is emptied (`logring_reset()`) before
it is destroyed: `logring_destroy()` alone deletes the root before the entries,
and a cut in between would leave entries that nothing names any more. That can
still happen to a log with an entry the library cannot read; `delete` says so.

An entry whose superblock is not bound is what the last step would leave, or an
application whose first build was interrupted. `delete` removes the entry. The
containers of such a half-built application, if it made any, are named nowhere
and stay in the store.

**What it cannot see.** The directory is taken at its word. A container whose
root id is kept only as a value inside another container, or elsewhere in the
superblock, is not found and its objects stay in the store. Nor can it tell
what an application with a superblock layout of its own owns, so a container
shared with such an application is not noticed.

**Cost.** About 9 KB of flash on the nRF5340, and in RAM two payloads for
kvhash and, above 8 KB payloads, a bigger shell stack.
`-DCONFIG_APP_DIAG_APP_DELETE=n` builds a read-only `diag` without the
container libraries.

### Logging

The build compiles in the stack's debug messages, which a product build leaves
out, and shows them from boot: `blob_db` (including its back end) and UBI at
DBG. Mount logs its classification of the two masters (`master A=ok
B=erased`, `A=foreign`) and the reason for a refusal. Logging is immediate, so
a message prints before the shell's reply to the command that caused it, and a
burst is not dropped.

### Tests

`sample.yaml` runs these scenarios on `native_sim` under twister:

- `app.diag`: boots to the shell, unmounted.
- `app.diag.mount`: mounts at boot, formatting a blank image.
- `app.diag.admin`: twister's shell harness types the commands in
  `test_shell.yml`. Format is refused without `yes`; then mount, a second
  mount, unmount, format.
- `app.diag.reboot`: `pytest/test_reboot.py` formats, reboots, and checks the
  app comes back unmounted and mounts the same store without formatting.
- `app.diag.export`: `pytest/test_export.py` imports a dump made by
  `scripts/blob_db_export.py` line by line (a damaged line, a resent one, a
  header to a store no longer empty), exports the store, and compares every
  object and `next_id`. One bucket holds 41 ids, more than export gathers in
  one pass.
- `app.diag.export.large`: the same with `CONFIG_BLOB_DB_LARGE_PAYLOADS=y`,
  so one object is segmented.
- `app.diag.structs`: `pytest/test_structs.py` imports an object in each
  format `diag` knows, current and past (`pytest/diag_fixtures.py`), and
  checks `scan`, `scan -a`, `roots` and `show`.
- `app.diag.structs.readonly`: the same without `diag app delete`.
- `app.diag.apps`: `pytest/test_apps.py` lists, shows and deletes applications,
  one of them left half-deleted by a power cut, and tries each refusal. The
  whole store is exported before and after: a delete removes the objects the
  application owns and changes no other.
- `app.diag.apps.limit_tables`, `app.diag.apps.limit_refs`:
  `pytest/test_apps_limits.py` in builds that track less than the store
  holds; they must say so and delete nothing.

CI also builds the nRF5340-DK firmware.
