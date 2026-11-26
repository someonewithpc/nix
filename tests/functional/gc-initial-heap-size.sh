#!/usr/bin/env bash

source common.sh

# The heap libgc reports growing to before evaluation allocates, in KiB
initialHeap() {
    GC_PRINT_STATS=1 nix eval --expr 1 2>&1 >/dev/null \
        | sed -n 's/^Grow heap to \([0-9]*\) KiB after 0 bytes allocated$/\1/p' \
        | sort -n | tail -1
}

unset GC_INITIAL_HEAP_SIZE NIX_CONFIG

default=$(initialHeap)
if [[ -z "$default" ]]; then
    skipTest "libgc does not report its heap size"
fi

# The heap is the size asked for plus libgc's own first 256 KiB or so
expectHeap() {
    local mib=$1 kib
    kib=$(initialHeap)
    (( kib >= mib * 1024 && kib < mib * 1024 + 1024 )) \
        || fail "expected a heap of $mib MiB, got $kib KiB"
}

# Smaller heaps than any size tried below, unless the host has under 320 MiB of RAM
(( default > 80 * 1024 )) || fail "default heap is only $default KiB"

confDir=$TEST_ROOT/gc-heap-conf
mkdir -p "$confDir"
cat > "$confDir/nix.conf" <<EOF
include $NIX_CONF_DIR/nix.conf
gc-initial-heap-size = 48M
EOF

NIX_CONF_DIR=$confDir expectHeap 48

NIX_CONF_DIR=$confDir NIX_CONFIG="gc-initial-heap-size = 40M" expectHeap 40

echo "gc-initial-heap-size = 44M" > "$TEST_ROOT/gc-heap-user.conf"
NIX_CONF_DIR=$confDir NIX_USER_CONF_FILES=$TEST_ROOT/gc-heap-user.conf expectHeap 44

NIX_CONF_DIR=$confDir GC_INITIAL_HEAP_SIZE=$((36 * 1024 * 1024)) expectHeap 36
