#!/bin/bash
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
COMMON="${HAKIOS_COMMON:-$HOME/hakios-work/hakios-xnu-kernel}"

[ -f "$COMMON/xnuloader/identity.h" ] || {
    (cd "$COMMON" && PLACEHOLDER=1 xnuloader/mkidentity.sh)
}

python3 "$ROOT/tools/mkfont8x16.py" "$HERE/font8x16.h"

CFLAGS=(--target=aarch64-linux-gnu -ffreestanding -nostdlib -fno-builtin -fno-stack-protector -mgeneral-regs-only -mstrict-align -Os -Wall -Wextra "-I$COMMON/xnuloader" "-I$HERE")

clang "${CFLAGS[@]}" -c "$HERE/start.S" -o "$HERE/start.o"
clang "${CFLAGS[@]}" -c "$HERE/sprdloader.c" -o "$HERE/sprdloader.o"
ld.lld -T "$HERE/link.ld" --gc-sections -o "$HERE/sprdloader.elf" "$HERE/start.o" "$HERE/sprdloader.o"
llvm-objcopy -O binary "$HERE/sprdloader.elf" "$HERE/sprdloader.bin"
ls -la "$HERE/sprdloader.bin"
