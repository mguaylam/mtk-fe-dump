#!/bin/sh
# Translate the raw kernel addresses of a capture's stacks.txt with the
# kernel-debug vmlinux of the same OpenWrt release.
# Usage: tools/symbolize.sh <vmlinux> <stacks.txt> [state-1.txt]
# With state-1.txt, the "kaslr anchor" line corrects for KASLR.
set -eu
export LC_ALL=C
VMLINUX=$1
STACKS=$2
GDB=${GDB:-$(command -v gdb-multiarch || command -v gdb)}
shift_=0
if [ $# -ge 3 ]; then
	run=$(sed -n 's/^kaslr anchor: kfree=\(0x\)\{0,1\}\([0-9a-f]*\).*/\2/p' "$3")
	img=$(readelf -sW "$VMLINUX" | awk '$8 == "kfree" && $4 == "FUNC" {print $2}')
	if [ -n "$run" ] && [ -n "$img" ]; then
		# Low 40 bits, as in gen-layout.sh: fits signed 64-bit shells.
		shift_=$((0x$(echo "$run" | cut -c7-) - 0x$(echo "$img" | cut -c7-)))
	fi
fi
set --
for a in $(grep -o '0xffff[0-9a-f]*' "$STACKS" | sort -u); do
	low=$((0x$(echo "$a" | cut -c9-) - shift_))
	set -- "$@" -ex "echo $a=" -ex "info symbol 0x$(echo "$a" | cut -c3-8)$(printf '%010x' "$low")"
done
MAP=$(mktemp)
trap 'rm -f "$MAP"' EXIT
"$GDB" -nx -batch "$@" "$VMLINUX" 2>/dev/null | grep -v '^warning' > "$MAP" || true
awk 'NR == FNR {i = index($0, "="); a = substr($0, 1, i - 1); s = substr($0, i + 1); sub(/ in section .*/, "", s); sym[a] = s; next}
     {for (k in sym) if (index($0, k)) {$0 = $0 "  " sym[k]; break}; print}' "$MAP" "$STACKS"
