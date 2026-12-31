---
myst:
  html_meta:
    "description": "BaltaDB is an open-source database for Zephyr microcontrollers. Run it on your board, cut the power, and send us the log. Students and first-time contributors are welcome."
    "property=og:title": "Got a Zephyr board? Help test BaltaDB"
    "property=og:description": "An open-source database for microcontrollers. Run it on your board, cut the power, send us the log. Students and first-time contributors welcome."
    "property=og:type": "website"
---

# Contributing to BaltaDB

**Do you have a board that runs Zephyr? You can help, even if this is your
first open-source contribution.**

BaltaDB is an open-source database for microcontrollers, built on
[Zephyr](https://www.zephyrproject.org/). It keeps a device's settings,
records, files and logs in flash memory, and it is designed so that a power cut
never leaves half-written data behind.

We have measured it on three boards, all with Nordic chips. We would like to
know how it does on yours.

There are three ways to take part. You don't need to know anything about
databases for the first one, and you don't need to ask before you start.

| | What you do | What you need |
|---|---|---|
| **1. [Run it on your board](#1-run-it-on-your-board)** | run a ready-made test, cut the power, send us the log | a Zephyr board |
| **2. [Build something with it](#2-build-something-with-it)** | write an application that stores data in BaltaDB | an idea and some C |
| **3. [Bring a problem or an idea](#3-bring-a-problem-or-an-idea)** | tell us what you tried to do and what got in the way | a real use case |

If you would rather start with something small, see the
[starter tasks](#starter-tasks).

## Try it on your PC first

No board is needed for this. You need Linux (WSL2 on Windows is fine) and a
[Zephyr development environment](https://docs.zephyrproject.org/latest/develop/getting_started/index.html).

```shell
west init -m https://github.com/wmilek/baltadb --mr main bdb-ws
cd bdb-ws
west update
west build -b native_sim baltadb/app_perf_kvdb -- \
    -DCONFIG_FLASH_SIMULATOR_SIMULATE_TIMING=y
```

Now run it three times. The second run stops in the middle of a rewrite, as if
the power had failed:

```shell
./build/zephyr/zephyr.exe --flash=test.bin
./build/zephyr/zephyr.exe --flash=test.bin --stop_at=0.15
./build/zephyr/zephyr.exe --flash=test.bin
```

The third run notices what happened, and checks every key:

```
POWER LOSS detected: gen 2 -> 3 bump was in flight
torn state: 646 keys still at gen <= 2, 122 already at gen 3
ATOMICITY PASS: every key wholly old or wholly new
```

That is the whole test. A simulator only imitates a power cut, though. Real
flash chips lose power in the middle of real writes, and that is why we need
your board.

## 1. Run it on your board

The test is `app_perf_kvdb`, the program you just ran. It writes 768 keys,
checks them after every reboot, and measures how long each step takes.

> **The test takes over the flash area it runs on.** Don't use a device that
> holds data you want to keep.

### Set up your board

Your flash needs erase blocks that are all the same size, 64 KB or smaller, and
a free area: 2 MB is plenty on an external chip, 128 KB is enough with 4 KB
blocks.

1. In `baltadb/app_perf_kvdb/boards/`, copy the `.overlay` file of a board that
   is already there and name it after yours. For example,
   `xiao_ble/nrf52840/sense` becomes `xiao_ble_nrf52840_sense.overlay`.
2. In your copy, place `storage_partition` on your flash. If the build then
   complains about the `/delete-node/` line, remove it: your board has no
   partition of that name to replace.
3. If your flash has 64 KB erase blocks, which is Zephyr's default for most
   external NOR chips, copy the `.conf` file too. With 4 KB blocks you don't
   need one.
4. If your chip is not from Nordic or ST, add your vendor's HAL to
   `name-allowlist` in `baltadb/west.yml`, for example `hal_espressif` or
   `hal_rpi_pico`, and run `west update` again.

### Run the test

```shell
west build -p always -b <your board> baltadb/app_perf_kvdb
west flash
```

Save everything the board prints on its console, from the first line to the
last.

1. **First run.** The board fills the store and ends with
   `done — store at gen 2`. This can take a few minutes on a large chip.
2. **Reset the board.** `VERIFY PASS (gen 2)` means that all the data survived
   the reboot.
3. **Reset it again, and cut the power** right after the first `WALK PASS`
   line. The board is now rewriting a quarter of the keys, which took about
   three seconds on our boards.
4. **Turn it back on.** You are looking for `POWER LOSS detected … bump was in
   flight`, followed by `ATOMICITY PASS`. If your console runs over the board's
   own USB port you may miss the first of the two; the second is enough. If
   both are missing, you cut the power too early or too late. Try again as often
   as you like.

**If it stops with an error on the `mount:` line,** the log above it says why.
`partition holds data` means that the flash still holds something else, and
BaltaDB refuses to overwrite data it doesn't recognize. In that case erase the area with your
programmer, or with Zephyr's
[flash shell sample](https://docs.zephyrproject.org/latest/samples/drivers/flash_shell/README.html),
and start again.

**If you see `FAIL`, you have found something important.** Please don't erase
the flash. [Open an issue](https://github.com/wmilek/baltadb/issues/new) with
the log: a failure helps us more than another pass.

### Send your results

Open a pull request with:

- your files from `boards/`, and the `west.yml` line if you added one;
- the raw log of the power cut and of the boot after it, in
  `app_perf_kvdb/results/<your board>/`;
- a section for your board in
  [`app_perf_kvdb/RESULTS.md`](https://github.com/wmilek/baltadb/blob/main/app_perf_kvdb/RESULTS.md):
  the board, the flash chip, the BaltaDB commit, and the times from the `bench`
  lines. Use the XIAO nRF52840 section as a template;
- a row in the table below.

Results of `app_perf_kvdb` so far:

| Board and flash | Speed | Reboot | Power cut |
|---|---|---|---|
| nRF5340 DK, MX25R64 8 MB | ✓ | ✓ | log wanted |
| Seeed XIAO nRF52840 Sense, P25Q16H 2 MB | ✓ | log wanted | log wanted |
| nRF52840 DK, MX25R64 8 MB | log wanted | log wanted | log wanted |
| **Your board** | | | |

*Reboot* and *Power cut* mean that a saved log shows the data surviving it.

Do you want to go further? The other `app_perf_*` programs measure the layers
underneath, down to the bare flash chip.

## 2. Build something with it

A real application shows us what no benchmark can: which features people use,
which are missing, and what a typical workload looks like. It can be a weekend
project. Some ideas:

- **A sensor logger** that keeps the newest measurements and drops the oldest.
- **A flight recorder** that remembers the last events before a crash.
- **An offline queue** that holds messages until the network is back.
- **A settings store** for Wi-Fi networks, calibration or user preferences.
- **A game** that saves its scores and progress.
- **A door lock** that knows its users and cards. Ours,
  [`app_cbor_persondb`](https://github.com/wmilek/baltadb/tree/main/app_cbor_persondb),
  holds 8 000 people.

To start, put your application in its own folder next to `baltadb/` in the
workspace you made above, and build it with `west build`. For simple
key-value data, enable `CONFIG_BLOB_DB` and `CONFIG_BLOBDB_KVDB`, mount the
store once, and use `kvdb`:

```c
kvdb_t db;

blob_db_mount();
rootreg_init();

kvdb_open(&db, "config", NULL);
kvdb_set(&db, "wifi.ssid", "home", 4);
```

The [`kvhash` sample](https://github.com/wmilek/baltadb/tree/main/samples/kvhash)
is the smallest complete program, and [](application_model.md) explains how to
arrange your own data. If you follow the superblock layout recommended there,
our diagnostics tool, [app_diag](tools/app_diag.md), can list your application
and its tables without being told anything about it.

Keep the code in your own repository, and open a pull request that adds a row
here:

| Application | What it stores | Stage |
|---|---|---|
| [`app_cbor_persondb`](https://github.com/wmilek/baltadb/tree/main/app_cbor_persondb) | people, cards and permissions for access control | maintained |
| **Yours** | | |

Every stage is welcome: an *idea* with a description, a *demo* that runs, a
*maintained* project, or something *in a product*.

Please also tell us your workload: how many records you have, how big they are,
and how often you read and write them. That is useful even if you can't share
the code, because we can turn it into a benchmark.

## 3. Bring a problem or an idea

Perhaps you tried BaltaDB and got stuck, or it can't do something you need.
Start a [discussion](https://github.com/wmilek/baltadb/discussions) and tell us:

- what your device does, and what it has to store;
- what you tried;
- what got in the way.

You don't need to have a solution. If you do have one, describe the problem
first anyway, because there may be a simpler way to solve it.

When it is clear what should change, it becomes an
[issue](https://github.com/wmilek/baltadb/issues). A change to the design or to
the format on flash also gets a short written proposal, like the ones under
*Design — proposals* in the menu, and is checked against our
[design principles](principles.md).

If you have found a bug, open an issue right away, with the log and the steps
that lead to it.

## Starter tasks

Each of these is small, useful, and a good first pull request:

- **Fill a "log wanted" cell** in [the table above](#send-your-results), if you
  have one of those boards.
- **Be the first with a chip that isn't from Nordic**: STM32, ESP32, RP2040 or
  any other.
- **Write a sample.** `samples/` has one for `kvhash`. `kvdb`, `blobfs` and
  `logring` each need one just as small.
- **Write a guide** to adding BaltaDB to a Zephyr project that already exists.
- **Fix this page.** If a step was unclear or didn't work for you, it will stop
  the next person too.

## Your first pull request

If you have never opened one, GitHub's guide to
[contributing to a project](https://docs.github.com/en/get-started/exploring-projects-on-github/contributing-to-a-project)
shows every step. For this project:

- Keep each pull request to one topic, and say what you did and how you
  tested it.
- If you changed code, run the tests first:
  `west twister -T baltadb -p native_sim`. GitHub runs them again on your pull
  request.
- Your contribution is published under the project's license,
  [Apache-2.0](https://github.com/wmilek/baltadb/blob/main/LICENSE).

**Stuck at any point?** Ask in
[Discussions](https://github.com/wmilek/baltadb/discussions). Beginner
questions are welcome, and so are half-finished results.
