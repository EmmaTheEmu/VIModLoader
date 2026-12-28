#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

if [ -n "${LLVM:-}" ]; then
    LLVM_BIN="$LLVM"
elif [ -x /usr/lib/llvm-20/bin/clang ]; then
    LLVM_BIN=/usr/lib/llvm-20/bin
elif [ -x /usr/lib/llvm-18/bin/clang ]; then
    LLVM_BIN=/usr/lib/llvm-18/bin
elif [ -n "${LLVM_CONFIG:-}" ] && [ -x "$(dirname "$LLVM_CONFIG")/clang" ]; then
    LLVM_BIN="$(dirname "$LLVM_CONFIG")"
elif command -v clang >/dev/null 2>&1; then
    LLVM_BIN="$(dirname "$(command -v clang)")"
else
    echo "ERROR: clang not found (set LLVM=/path/to/llvm/bin)" >&2
    exit 1
fi

HOST_RPF="../game/01.003.001/host_rpf.h"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

"$LLVM_BIN/clang" -E -P -x c -I../game/01.003.001 rpf_hooks.ld -o "$TMP/rpf_hooks.ld"

"$LLVM_BIN/clang" -target x86_64-unknown-freebsd -Oz -fPIC -fvisibility=hidden \
    -fno-plt -fno-stack-protector -fno-builtin -mno-red-zone -mno-sse -ffreestanding -nostdlib \
    -I../game/01.003.001 -Wall -Wextra -Werror -c rpf_hooks.c -o "$TMP/rpf_hooks.o"

"$LLVM_BIN/ld.lld" -T "$TMP/rpf_hooks.ld" --nostdlib --gc-sections --orphan-handling=error -e rpf_head \
    "$TMP/rpf_hooks.o" -o "$TMP/rpf_hooks.elf"

python3 - "$LLVM_BIN/llvm-objdump" "$TMP/rpf_hooks.elf" "$HOST_RPF" <<'PY'
import pathlib, re, subprocess, sys
objdump, elf, hdr = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3]).read_text()
def macro(name):
    m = re.search(rf'#define\s+{name}\s+(0x[0-9a-fA-F]+|\d+)', hdr)
    if not m:
        sys.exit(f"missing {name} in {sys.argv[3]}")
    return int(m.group(1), 0)
code_base = macro("RPF_RVA_CODE_BASE")
code_end = code_base + macro("RPF_CODE_ROOM")
dis = subprocess.check_output([objdump, "-d", elf], text=True)
bad = []
for line in dis.splitlines():
    if "%rip" in line and "lea" not in line.lower():
        m = re.search(r"#\s*0x([0-9a-fA-F]+)", line)
        if m and code_base <= int(m.group(1), 16) < code_end:
            bad.append(line)
if bad:
    print("FATAL: XO violation (data read from .text):", file=sys.stderr)
    for l in bad:
        print(" ", l, file=sys.stderr)
    sys.exit(1)
PY

"$LLVM_BIN/llvm-objcopy" -O binary --only-section=.text "$TMP/rpf_hooks.elf" "$TMP/rpf_hooks.bin"

python3 - "$TMP/rpf_hooks.bin" "$HOST_RPF" <<'PY'
import pathlib, re, sys
b = pathlib.Path(sys.argv[1]).read_bytes()
hdr = pathlib.Path(sys.argv[2]).read_text()
room = int(re.search(r'#define\s+RPF_CODE_ROOM\s+(0x[0-9a-fA-F]+|\d+)', hdr).group(1), 0)
if len(b) > room:
    sys.exit(f"FATAL: rpf_hooks.bin ({len(b)} B) exceeds RPF_CODE_ROOM ({room})")
lines = ["#pragma once", "#include <stdint.h>", f"static const uint8_t kRpfHooksBin[{len(b)}] = {{"]
for i in range(0, len(b), 16):
    chunk = ", ".join(f"0x{x:02x}" for x in b[i:i+16])
    lines.append(f"    {chunk},")
lines.append("};")
pathlib.Path("rpf_hooks_bin.h").write_text("\n".join(lines) + "\n")
print(f"rpf_hooks_bin.h: {len(b)} / {room} B (XO ok)")
PY
