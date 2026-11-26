#!/usr/bin/env bash

# The daemon forks the worker for the next connection ahead of time, with
# the store open. While it waits, it must not keep the store's schema
# from being upgraded, and it must notice an upgrade made meanwhile

source common.sh

TODO_NixOS

clearStore
startDaemon

# Connections in a row each get a worker
for i in 1 2 3; do
    [[ $(nix-instantiate --eval --expr "$i + 1") = $((i + 1)) ]]
done

# Concurrent connections too
pids=()
for i in 1 2 3 4; do
    nix-store --query --hash "$(nix-store --add ./config.nix)" > "$TEST_ROOT/spare-$i" &
    pids+=($!)
done
for pid in "${pids[@]}"; do
    wait "$pid"
done
for i in 2 3 4; do
    diff "$TEST_ROOT/spare-1" "$TEST_ROOT/spare-$i"
done

# An idle spare holds no lock that an upgrade waits for
if [[ -n "$(type -p flock)" ]]; then
    flock --exclusive --nonblock "$NIX_STATE_DIR/db/big-lock" true
fi

# The spare that serves the next connection notices a schema changed
# while it waited, and opens the store again, which fails as a worker
# forked then would have
schema="$NIX_STATE_DIR/db/schema"
version=$(< "$schema")
printf %s $((version + 1)) > "$schema"
(! nix-store --add ./config.nix)
printf %s "$version" > "$schema"
nix-store --add ./config.nix > /dev/null

killDaemon
