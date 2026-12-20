#!/bin/sh
# Copyright (c) 2026
# SPDX-License-Identifier: Apache-2.0
#
# Code size of the id -> bucket resolvers in resolvers.c, for Cortex-M33 at
# -Os (doc/proposals/2026-12-20-volume-resize.md). NOT a build of the
# project. Needs arm-none-eabi-gcc (or pass another compiler as $1).
set -e

CC=${1:-arm-none-eabi-gcc}
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

$CC -mcpu=cortex-m33 -mthumb -Os -ffunction-sections -c \
    "$HERE/resolvers.c" -o "$OUT/r.o"
echo "bytes  function (static helpers are inlined at -Os)"
${CC%gcc}nm --size-sort -S -t d "$OUT/r.o" | awk '$3 ~ /[Tt]/ {
	printf "%5d  %s\n", $2, $4 }'
echo
echo "64-bit divisions (__aeabi_uldivmod / __aeabi_ldivmod calls) per function:"
${CC%gcc}objdump -d "$OUT/r.o" | awk '
	/^[0-9a-f]+ <.*>:$/ { f = $2; gsub(/[<>:]/, "", f) }
	/bl.*__aeabi_u?ldivmod/ { n[f]++ }
	END { for (f in n) printf "%3d  %s\n", n[f], f }' | sort -k2
