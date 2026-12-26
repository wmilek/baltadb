# app_diag — BaltaDB diagnostics

A shell for looking inside a BaltaDB store: what the partition holds, which
objects are live, what structure each one is, and whether the store mounts.
It is also how a store's content is taken off a device and put back.

## Two parts: on the device and on the host

```
        ON THE DEVICE                                  ON THE HOST
 ┌─────────────────────────────┐              ┌──────────────────────────────────┐
 │ app_diag firmware           │  raw flash   │ app_diag built for native_sim    │
 │ nRF5340-DK · nRF54L15-DK    │  dump (probe)│ the same shell, on an image file │
 │                             │ ───────────► │   ./zephyr.exe --kvdb=image.bin  │
 │ shell on the console UART,  │              │                                  │
 │ working on the live store   │  export      │ scripts/blob_db_export.py        │
 │                             │  capture     │ checks and unpacks an export     │
 │                             │ ───────────► │ capture, and turns it back into  │
 │                             │ ◄─────────── │ import commands for either shell │
 │                             │  import lines│                                  │
 └─────────────────────────────┘              └──────────────────────────────────┘
```

- **On the device**, `app_diag` is a firmware image you flash in place of the
  product firmware. Its shell runs on the board's console and works on the
  store in the board's flash.
- **On the host**, the very same firmware is built for `native_sim`. Its
  simulated flash device is the storage partition and nothing else, so the
  file backing it *is* a partition image: a dump read from a device with a
  debug probe opens unchanged, and an image made on the host can be programmed
  back.
- **The host script** `scripts/blob_db_export.py` is the other half of
  `blob_db export` and `blob_db import`. It checks a console capture, unpacks
  the objects into files, and turns a capture or a directory of files back
  into import commands.

Both shells run the same code, so every command below works in both places,
and the host reads the format with the library that wrote it: there is no
second implementation of the format to drift from the first. The plan this is
the first step of is
[`doc/proposals/2026-11-02-kvdb-tools.md`](../doc/proposals/2026-11-02-kvdb-tools.md).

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
[`doc/tools/blob_db_export.md`](../doc/tools/blob_db_export.md).

### `diag`: recognise the structures

From `app_diag/src/diag_*.c` (`CONFIG_APP_DIAG_STRUCT`). `blob_db` stores ids
and bytes; `diag` tells from the bytes what each object is. All of them only
read.

| Command | What it does |
|---|---|
| `diag scan` | classifies every live object; lists the structure heads, anything suspect and what the registry points at, then a count and byte total per type and variant |
| `diag scan -a` | the same, listing every object |
| `diag roots` | the root registry (id 1), each root, and what each root points at |
| `diag show <id>` | one object decoded in full, every id it references included |
| `diag show <id> <type>` | the object decoded as `<type>`, whatever it looks like: a bucket or a log entry carries no magic |
| `diag formats` | the types, and the past variants of each, that this build knows; needs no mount |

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

## On the device

Build for the board, flash it, and open the board's console.

```bash
west build -b nrf5340dk/nrf5340/cpuapp -d build/diag_dk baltadb/app_diag
west flash -d build/diag_dk
```

- **nRF5340-DK:** the shell is on the console UART. The storage partition is
  the first 8 MB of the external MX25R64 on QSPI. A raw dump of that range
  opens unchanged in the host build.
- **nRF54L15-DK** (`-b nrf54l15dk/nrf54l15/cpuapp`): the shell is on the first
  VCOM. The storage partition is the whole MX25R64 (8 MB, 64 KB erase blocks),
  which on this board is on SPI00, so its write block is 1 B. An image from
  this board does not open in the nRF5340-DK build or the default `native_sim`
  build, nor the other way round. The SoC's internal `storage_partition` is
  removed, so `storage` names the external part only.

On a device, send `import` lines one at a time, each after the previous reply:
the shell has no flow control on its input. A device build stages one slot's
payload per object by default (`CONFIG_BLOB_DB_SHELL_IMPORT_BUF_SIZE`).

## On the host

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

### Inspect an image

```bash
printf 'blob_db mount\nblob_db info\ndiag roots\ndiag scan\n' | \
  ./build/diag/zephyr/zephyr.exe --kvdb=storage.bin -stop_at=2
```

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

### Take the content off and put it back

Export from either shell into a capture, check it, and unpack it:

```bash
printf 'blob_db mount\nblob_db export\n' | \
  ./build/diag/zephyr/zephyr.exe --kvdb=storage.bin -stop_at=10 > dump.log
python3 baltadb/scripts/blob_db_export.py verify dump.log
python3 baltadb/scripts/blob_db_export.py extract dump.log -o store/
```

Each line carries its own CRC, so log output printed between or inside the
lines does no harm. Restoring into a new image is a pipe; `-no-rt` runs the
simulation as fast as the host can:

```bash
python3 baltadb/scripts/blob_db_export.py commands --format dump.log | \
  ./build/diag/zephyr/zephyr.exe --kvdb=restored.bin -no-rt -stop_at=600
```

The same works from `store/` after editing it, or from a directory made by
hand. A dump holds objects, not sectors, so the restoring build may differ
from the one that exported: another geometry, the other back end, a later
format. The host build stages objects of up to 128 KB.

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

## Reference

### What `diag` recognises

It knows the variants earlier firmware wrote too, so an old image is named and
decoded as well:

| Type | Recognised by | Variants |
|---|---|---|
| `rootreg` | `RREG` | v1 |
| `kvdb` | `KVDB`, 32 bytes | v1 |
| `blobfs` | `BFS1` | v1 bare (16 B, 2026-08) · v1 with rename intent (2026-09) · v2 directories (2026-10); packed since 2026-11, padded to the writer's u64 alignment (4 or 8) before |
| `persondb` | CBOR map, key 1 = version | v1 people shards (2026-08) · v2 table directory (2026-10) |
| `kvhash` | `KVHA`, or `KVHD` mid-destroy | v1 one level (2026-07) · v2 depth (2026-08) · v3 spill (2026-10) |
| `logring` | `CLOG` | ring v1, the whole log inline (2026-07) · chain v1 root (2026-10) |
| `kvbucket` | layout only | kvhash bucket, inline or spilled entries; blobfs dirents and CBOR values shown as such |
| `logentry` | layout only | logring chain entry |
| `cbor` | one well-formed CBOR array or map | e.g. a spilled persondb record |

Each verdict is a guess from bytes. A magic whose length checks agree is a
strong one; a type without a magic is marked `[shape]`, and a magic whose other
fields disagree is marked `[suspect: ...]`. A file body or a spilled value can
hold any bytes, another structure's magic included; spilled keys and values and
file bodies have no layout to recognise and count as `unknown`.

`scan` and `roots` report a registered root, or a field of one, that names no
object as `unbound`. That is normal for a structure created lazily, or one a
crash interrupted before its first bind. Telling a leaked object from a live
one needs the whole reference graph, which is step 4 of the
[tools plan](../doc/proposals/2026-11-02-kvdb-tools.md).

The commands use only `blob_db_size()`, `blob_db_read()` and the inspect API.
An object is read into one buffer of `CONFIG_APP_DIAG_BUF_SIZE` bytes (default:
one payload); a larger one is judged by its first bytes.

The formats are copied into `src/diag_decode.c`, with the commit each layout
comes from; the libraries carry no diagnostic code. When a library changes a
format, add the new variant there and keep the old one.
`pytest/diag_fixtures.py` builds an object of each, which `app.diag.structs`
imports and checks.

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

CI also builds the nRF5340-DK firmware.
