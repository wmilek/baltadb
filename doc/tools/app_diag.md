# Diagnostics: looking inside a store

Status: **as built** (`app_diag/`) · 2026-12-26
· Part of [the kvdb tools proposal](../proposals/2026-11-02-kvdb-tools.md)

A database on a device is a black box until something goes wrong. Then the
questions come quickly: *does the store still mount, and if not, why? How full
is it? What exactly is in it? Can we get the data off this unit, look at it on
a PC, and put it on another one?* BaltaDB answers them with one diagnostics
firmware, `app_diag`, and a small host script. This page explains what kinds of
diagnostics they make possible and what to expect from each. The complete
reference — every command, its arguments, every workflow step — is the
[`app_diag` README](https://github.com/wmilek/baltadb/blob/main/app_diag/README.md).

## What you can find out

**Whether the store mounts, and why not.** Mounting is where a damaged or
foreign store shows itself. `app_diag` mounts only when asked, and when the
mount is refused it says what the refusal can mean and what to do about it: a
store in a format this build does not read (left untouched, can be formatted
away), a build that does not match the partition (rebuild), no usable master
record on a partition that is not blank, or a flash error. The library's log,
shown at debug level, names which of them actually happened — for example how
it judged each of the two master records.

**How full the store is, and where.** The object store keeps its objects in
buckets, one per flash block. You can see the whole store's occupancy, the
fullest buckets, a single bucket slot by slot, and where any one object lives
and what happened to it over time. You can see how much maintenance —
compaction and the erases it needs — is waiting, and run it on demand. Flash
operation counters show how much a sequence of commands actually read, wrote
and erased.

**What is stored, and what it means.** At the object level you get ids and
bytes. One level up, `app_diag` recognises the structures built from those
objects and decodes them: the root registry and what each application
registered, kvdb stores and their keys, blobfs directories and files, each
application's superblock and its tables, hash maps and their buckets, logs and
their entries. It also knows the formats earlier firmware wrote, so an old store
is read as well. An object that looks wrong is marked *suspect*, and an entry that
points at nothing is reported as *unbound*.

**Which applications live in the store, and removing one.** Firmware changes,
and an application that is gone leaves its data behind. `diag app` lists the
installed applications and the data structures each one owns, and deletes an
application with everything that belongs to it, leaving the others as they
are. It works for any application, yours included, that describes itself with
[the recommended superblock](../application_model.md#21-the-table-directory).
The tool knows no application by name, and nothing has to be added to it for a
new one.

**The data itself, off the device and back.** Every live object can be printed
on the console as checksummed text lines. A host script checks the capture,
asks for exactly the lines that were damaged in transit, unpacks the objects
into files you can read, compare or edit, and turns them back into commands
that restore the store — with every object id kept — on a device or into an
image file. Because the dump holds objects, not flash sectors, it can be
restored into a different flash geometry, the other back end, or a newer
format.

**The raw flash, byte for byte.** When nothing else can be trusted, the raw
partition read with a debug probe is the evidence. It opens unchanged on a PC,
where the same firmware can look at the bytes before mounting, then mount the
image exactly as the device would, and go on to every check above.

## Three ways to work

**At the device's console.** Flash `app_diag` in place of the product firmware
and type commands. This is the quickest way to answer "what is going on with
this unit?":

```
kvdb:~$ blob_db mount
kvdb:~$ blob_db stats
kvdb:~$ diag roots
```

**On the device, with the host script for the bigger jobs.** The device prints;
the script on the PC collects, checks, unpacks and restores. This is how data
leaves a unit — for a bug report, an archive, or a move to another device:

```
python3 scripts/blob_db_export.py verify dump.log
python3 scripts/blob_db_export.py extract dump.log -o store/
```

**On a PC, on a dump.** The same firmware built for `native_sim` takes a
partition image as its flash. Every command works the same way as on the
device, but on a copy, with no hardware on the desk; a whole restore runs as
one pipe:

```
./build/diag/zephyr/zephyr.exe --kvdb=device.bin
```

These are the same commands from the same code in all three places: the host
reads the format with the library that wrote it, not with a second
implementation that could drift from it.

## Three levels of detail

The levels are the layers of [the architecture](../architecture.md).

| Level | What you see | How |
|---|---|---|
| **L0 — the partition** | every byte of the storage partition, live data, garbage and metadata alike | a raw image read with a debug probe, opened on a PC |
| **L1 — the objects** | every live object with its id, and how the store holds them: buckets, slots, occupancy | the `blob_db` commands; `blob_db export` for a dump |
| **L1½–L3 — the structures** | what the objects mean: the registry, the data structures, the stores and application data built on them | the `diag` commands |

A typical investigation goes up the levels: look at the raw bytes, mount,
check the object store, then read the structures. A typical data move stays at
L1: export, check, restore.

## What it will not do to your data

A diagnostic session should not destroy what it was opened to examine. Nothing
mounts until you type `blob_db mount`, because mounting itself may write: it
finishes an interrupted compaction and formats a blank partition. Automatic
reformatting of a corrupt store and background maintenance are switched off in
this firmware. The inspection and `diag` commands only read, with one exception,
`diag app delete`. The commands that write — `format yes`, `import`, `maintain`
with a budget, `diag app delete … yes`, and the raw `flash` write and erase
commands — say so. `format` does nothing without the word `yes`, and
`diag app delete` without it only checks whether the application can go. On a
PC, work on a copy of the image.

## What to keep in mind

- **The build must match the store.** Flash geometry, the back end and the
  format options are compiled in, as they are in the product. The default
  build matches the nRF5340-DK's 8 MB partition; for other firmware the
  options are passed at build time. A mismatch is refused at mount, without
  writing. An object-level dump does not have this limit.
- **The structure view does not repair.** `diag` decodes what it finds; it can
  remove a whole application, but it does not mend a damaged structure, and it
  cannot yet tell a leaked object from a live one — that needs a walk of the
  whole reference graph, planned as a layered consistency check.
- **Restoring on a device is line by line.** The shell has no flow control, so
  import lines are sent one at a time, each after the previous reply.
- **Planned next**: building an image from a description (for factory
  provisioning and test fixtures), comparing two images by keys and paths
  rather than bytes, and the consistency check — see the
  [tools proposal](../proposals/2026-11-02-kvdb-tools.md).

## Where to go next

- The [`app_diag` README](https://github.com/wmilek/baltadb/blob/main/app_diag/README.md):
  every command with its arguments and effect, the boards, step-by-step
  workflows, and what `diag` recognises.
- [The export / import line format](blob_db_export.md): what a dump contains,
  and the host script's checks.
