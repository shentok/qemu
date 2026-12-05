#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Link a Rust static library into one relocatable object whose only
# global symbols are those matching the given patterns.  The Rust
# standard library and everything else in the object become local, so
# the object can be linked into binaries that contain other Rust code.
#
# Usage: localize-staticlib.sh OBJCOPY OUTPUT INPUT PATTERN... -- CC...

set -e
objcopy="$1"; out="$2"; in="$3"
shift 3
keep=
while [ "$1" != "--" ]; do
    keep="$keep --keep-global-symbol=$1"
    shift
done
shift

"$@" -r -nostdlib -o "$out.tmp" -Wl,--whole-archive "$in" -Wl,--no-whole-archive

# COMDAT groups, such as DW.ref.rust_eh_personality, would be merged with
# those of the other Rust code in the binary, while the symbols that refer
# to them are now local.  Give them names of their own, unique to this
# object, as there can be several such objects in one binary.
tag=$(basename "$out" | tr -c 'A-Za-z0-9_\n' '_')
redefine=
groups=$(readelf -gW "$out.tmp" |
         sed -n "s/^COMDAT group section .*\[\(.*\)\] contains.*/\1/p")
for sig in $groups; do
    redefine="$redefine --redefine-sym=$sig=localized.$tag.$sig"
done
"$objcopy" --wildcard $keep $redefine "$out.tmp" "$out"
rm -f "$out.tmp"
