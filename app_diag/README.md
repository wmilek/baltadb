# app_diag — BaltaDB diagnostics

A firmware for looking inside a BaltaDB store: what the partition holds, which
objects are live, what structure each one is, and whether the store mounts. It
is also how a store's content is taken off a device, examined and put back.

**The full guide — every command, the dump levels and worked examples — is
[published here](https://wmilek.github.io/baltadb/tools/app_diag.html)**
(source: [`doc/tools/app_diag.md`](../doc/tools/app_diag.md)).

## Three ways to use it

1. **An interactive shell on the device.** Flash `app_diag` in place of the
   product firmware, open the board's console, and type commands.
2. **The device, with a host script for the bigger jobs.** The device prints
   its objects with `blob_db export`; `scripts/blob_db_export.py` checks the
   console capture, unpacks the objects into files, and turns them back into
   `blob_db import` commands.
3. **The same build on `native_sim`, on dumps.** The same firmware, built for
   the host, opens a partition image as its flash, so a dump taken from a
   device is examined, exported or restored on a PC with the same commands.

It works on dumps at three levels: **L0**, the raw partition image; **L1**, the
`blob_db` objects with their ids; and **L1½–L3**, the structures decoded by
`diag` — the root registry, the data structures, and the stores and
application data built on them.

Nothing mounts until `blob_db mount` (or `blob_db format yes`) is typed, so a
session can look at a store without changing it.

## Build

```bash
# on the device
west build -b nrf5340dk/nrf5340/cpuapp -d build/diag_dk baltadb/app_diag    # or nrf54l15dk/nrf54l15/cpuapp
west flash -d build/diag_dk

# on the host, on an image file
west build -b native_sim -d build/diag baltadb/app_diag
./build/diag/zephyr/zephyr.exe --kvdb=storage.bin
```

The build must match the firmware that wrote the store: by default an 8 MB
partition with 64 KB erase blocks on the UBI back end, as on the nRF5340-DK.
The [guide](https://wmilek.github.io/baltadb/tools/app_diag.html#the-build-must-match-the-image)
says how to match another firmware.

## Tests

`sample.yaml` runs `app.diag`, `app.diag.mount`, `app.diag.admin`,
`app.diag.reboot`, `app.diag.export`, `app.diag.export.large` and
`app.diag.structs` on `native_sim`; the guide says what each checks.
