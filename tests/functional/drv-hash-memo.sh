#!/usr/bin/env bash

# The store keeps the masked hashes of input derivations in
# drv-hashes.sqlite next to its database. A missing, corrupt or foreign
# memo must never change which derivations the store accepts

source common.sh

TODO_NixOS

clearStore
startDaemon

memo="$NIX_STATE_DIR/db/drv-hashes.sqlite"

topExpr() {
    echo "let dep = derivation { name = \"memo-dep\"; builder = \"/bin/sh\"; system = \"x\"; };
      in derivation { name = \"memo-top-$1\"; builder = \"/bin/sh\"; system = \"x\"; inherit dep; }"
}

# A daemon worker that has not seen the input yet checks a new
# derivation, so it gets the input's hash from the memo or the store
addTop() {
    local drv json
    drv=$(nix-instantiate --expr "$(topExpr "$1")")
    json=$(nix derivation show "$drv" | jq '.derivations[]')
    nix-store --delete "$drv" > /dev/null
    [[ $(nix derivation add <<< "$json") = "$drv" ]]
}

addTop 1
[[ -f $memo ]]
addTop 2

# Garbage in place of the database is reset
rm -f "$memo"-wal "$memo"-shm
head -c 8192 /dev/urandom > "$memo"
addTop 3
[[ $(head -c 15 "$memo") = "SQLite format 3" ]]
addTop 4

# A missing file is created again
rm -f "$memo" "$memo"-wal "$memo"-shm
addTop 5
[[ -f $memo ]]

if [[ -n "$(type -p sqlite3)" ]]; then
    dep=$(nix-instantiate --expr 'derivation { name = "memo-dep"; builder = "/bin/sh"; system = "x"; }')
    [[ $(sqlite3 "$memo" "select count(*) from MaskedHashesV1 where path = '$dep'") = 1 ]]

    wrong="d sha256:$(printf '%064d' 0)"

    # A row whose checksum does not match is a miss
    sqlite3 "$memo" "update MaskedHashesV1 set value = '$wrong' where path = '$dep'"
    addTop 6

    # Rows are read: a wrong hash with a matching checksum makes the
    # daemon reject the derivation
    chk=$(printf '%s\n%s' "$dep" "$wrong" | sha256sum | head -c 16)
    sqlite3 "$memo" "update MaskedHashesV1 set value = '$wrong', checksum = '$chk' where path = '$dep'"
    expectStderr 1 nix-instantiate --expr "$(topExpr 7)" | grepQuiet "has incorrect output"

    # Tables of other versions are left alone
    sqlite3 "$memo" "delete from MaskedHashesV1; create table MaskedHashesV2 (x); insert into MaskedHashesV2 values (1)"
    addTop 8
    [[ $(sqlite3 "$memo" "select count(*) from MaskedHashesV2") = 1 ]]

    # Garbage collection drops the rows of the derivations it deletes
    [[ $(sqlite3 "$memo" "select count(*) from MaskedHashesV1 where path = '$dep'") = 1 ]]
    nix-store --gc > /dev/null
    [[ ! -e $dep ]]
    [[ $(sqlite3 "$memo" "select count(*) from MaskedHashesV1 where path = '$dep'") = 0 ]]
fi

killDaemon
