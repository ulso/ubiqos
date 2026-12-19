#!/bin/bash
# The SD card's write stream and PIO program on this Mac: run.sh OUTDIR
O=${1:?outdir}; R=$(cd "$(dirname "$0")/../.." && pwd)
P=$(ls -d ~/.pico-sdk/tools/*/pioasm/pioasm 2> /dev/null | tail -1); P=${PIOASM:-$P}
mkdir -p "$O" && "$P" "$R/third_party/pico_sd_card/sd_card.pio" "$O/sd_card.pio.h" || exit 1
clang -g -O1 -Wall -Wno-unused -fsanitize=address,undefined -I"$O" "$R/tools/sd_host/stream.c" -o "$O/stream" || exit 1
python3 "$R/tools/sd_host/card.py" "$O/stream" "$O/sd_card.pio.h"
