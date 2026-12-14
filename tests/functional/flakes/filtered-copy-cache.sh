#!/usr/bin/env bash

source ./common.sh

requireGit

repo=$TEST_ROOT/repo

createGitRepo "$repo"

mkdir -p "$repo/dir"
echo a > "$repo/a"
echo skip > "$repo/skip"
echo b > "$repo/dir/b"

cat > "$repo/flake.nix" <<EOF
{
  outputs = { ... }: {
    keep = builtins.path {
      path = ./.;
      name = "src";
      filter = p: t: builtins.trace "filter \${baseNameOf p} \${t}" (baseNameOf p != "skip");
    };
    all = builtins.path {
      path = ./.;
      name = "src";
      filter = p: t: builtins.trace "filter \${baseNameOf p} \${t}" true;
    };
  };
}
EOF

git -C "$repo" add .
git -C "$repo" commit -m init

ref="git+file://$repo?ref=master"

# A miss, then a hit: the same path and the same filter calls in the same order
out1=$(nix eval --no-eval-cache --raw "$ref#keep" 2> "$TEST_ROOT/err1")
out2=$(nix eval --no-eval-cache --raw -vvvv "$ref#keep" 2> "$TEST_ROOT/err2")
[[ "$out1" = "$out2" ]]
grepQuiet "filtered source path .* cache hit" "$TEST_ROOT/err2"
diff <(grep "^trace: filter" "$TEST_ROOT/err1") <(grep "^trace: filter" "$TEST_ROOT/err2")
[[ $(grep -c "^trace: filter" "$TEST_ROOT/err1") = 5 ]]
[[ -e "$out1/a" && -e "$out1/dir/b" && ! -e "$out1/skip" ]]

# Other answers are another entry
out3=$(nix eval --no-eval-cache --raw "$ref#all" 2> /dev/null)
[[ "$out3" != "$out1" && -e "$out3/skip" ]]

# A hit whose path is gone copies it again
nix store delete "$out1"
[[ ! -e "$out1" ]]
[[ $(nix eval --no-eval-cache --raw "$ref#keep" 2> /dev/null) = "$out1" ]]
[[ -e "$out1/a" && ! -e "$out1/skip" ]]

# Read-only evaluation finds the same path
[[ $(nix eval --no-eval-cache --raw --read-only "$ref#keep" 2> /dev/null) = "$out1" ]]
