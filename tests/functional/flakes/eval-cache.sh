#!/usr/bin/env bash

source ./common.sh

requireGit

# Test basic caching: trace should only appear on first evaluation
basicCacheDir="$TEST_ROOT/basic-cache-flake"
createGitRepo "$basicCacheDir" ""
cp "${config_nix}" "$basicCacheDir/"
git -C "$basicCacheDir" add config.nix
git -C "$basicCacheDir" commit -m "config.nix"

cat >"$basicCacheDir/flake.nix" <<EOF
{
  description = "Basic cache test";
  outputs = { self }: let inherit (import ./config.nix) mkDerivation; in {
    # Assert pure-eval is enabled (builtins.currentSystem is unavailable in pure mode)
    packages.$system.default = assert builtins ? currentSystem -> throw "pure-eval not enabled";
      builtins.trace "basic-test-evaluating" (mkDerivation {
        name = "cached-build";
        buildCommand = "echo hello > \\\$out";
      });
  };
}
EOF

git -C "$basicCacheDir" add flake.nix
git -C "$basicCacheDir" commit -m "Init"

clearBinaryCache

# First build should show trace
nix build --no-link "$basicCacheDir" 2>&1 | grepQuiet 'trace: basic-test-evaluating'

# Second build should use cache, no trace output
nix build --no-link "$basicCacheDir" 2>&1 | grepQuietInverse 'trace: basic-test-evaluating'

# Third build should also use cache, no trace output
nix build --no-link "$basicCacheDir" 2>&1 | grepQuietInverse 'trace: basic-test-evaluating'

# Test edge cases with separate flake
flake1Dir="$TEST_ROOT/eval-cache-flake"

createGitRepo "$flake1Dir" ""
cp ../simple.nix ../simple.builder.sh "${config_nix}" "$flake1Dir/"
git -C "$flake1Dir" add simple.nix simple.builder.sh config.nix
git -C "$flake1Dir" commit -m "config.nix"

cat >"$flake1Dir/flake.nix" <<EOF
{
  description = "Fnord";
  outputs = { self }: let inherit (import ./config.nix) mkDerivation; in {
    foo.bar = throw "breaks";
    drv = mkDerivation {
      name = "build";
      buildCommand = ''
        echo true > \$out
      '';
    };
    stack-depth =
      let
        f = x: if x == 0 then true else f (x - 1);
      in
        assert (f 100); self.drv;
    ifd = assert (import self.drv); self.drv;
  };
}
EOF

git -C "$flake1Dir" add flake.nix
git -C "$flake1Dir" commit -m "Init"

expect 1 nix build "$flake1Dir#foo.bar" 2>&1 | grepQuiet 'error: breaks'
expect 1 nix build "$flake1Dir#foo.bar" 2>&1 | grepQuiet 'error: breaks'

# Stack overflow error must not be cached
expect 1 nix build --max-call-depth 50 "$flake1Dir#stack-depth" 2>&1 \
  | grepQuiet 'error: stack overflow; max-call-depth exceeded'
# If the SO is cached, the following invocation will produce a cached failure; we expect it to succeed
nix build --no-link "$flake1Dir#stack-depth"

# Conditional error should not be cached
expect 1 nix build "$flake1Dir#ifd" --option allow-import-from-derivation false 2>&1 \
  | grepQuiet 'error: cannot build .* during evaluation because the option '\''allow-import-from-derivation'\'' is disabled'
nix build --no-link "$flake1Dir#ifd"

# nix eval answers from the cache and prints what a fresh eval prints
evalDir="$TEST_ROOT/eval-cache-eval"
createGitRepo "$evalDir" ""
cp "${config_nix}" "$evalDir/"
cat >"$evalDir/flake.nix" <<EOF2
{
  outputs = { self }: let inherit (import ./config.nix) mkDerivation; in rec {
    drv = builtins.trace "eval-drv" (mkDerivation {
      name = "eval-cache-eval";
      buildCommand = "echo \$(cat \${./data}) > \\\$out";
    });
    str = builtins.trace "eval-str" "hello";
    slash = "/not/a/path";
    path = ./data;
    big = 4294967297;
    yes = true;
    sub = builtins.readFile ./sub/data;
  };
}
EOF2
echo one >"$evalDir/data"
git -C "$evalDir" add config.nix flake.nix data
git -C "$evalDir" commit -m Init

for attr in drv.drvPath str slash path big yes; do
  fresh=$(nix eval --no-eval-cache "$evalDir#$attr")
  [[ $(nix eval "$evalDir#$attr") = "$fresh" ]]
  [[ $(nix eval "$evalDir#$attr") = "$fresh" ]]
  [[ $(nix eval --json "$evalDir#$attr") = $(nix eval --no-eval-cache --json "$evalDir#$attr") ]]
done
NIX_ALLOW_EVAL=0 nix eval "$evalDir#drv.drvPath" 2>&1 | grepQuietInverse 'trace: eval-drv'
NIX_ALLOW_EVAL=0 nix eval "$evalDir#str"
NIX_ALLOW_EVAL=0 nix eval "$evalDir#big"
NIX_ALLOW_EVAL=0 nix eval "$evalDir#yes"
# A string without context may be a cached path, so it is evaluated
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalDir#slash"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalDir#path"

# A cached drvPath whose derivation was deleted is evaluated again
drvPath=$(nix eval --raw "$evalDir#drv.drvPath")
nix-store --delete "$drvPath"
[[ ! -e "$drvPath" ]]
[[ $(nix eval --raw "$evalDir#drv.drvPath") = "$drvPath" ]]
[[ -e "$drvPath" ]]
NIX_ALLOW_EVAL=0 nix eval --read-only "$evalDir#str"

# Editing a file in a dirty tree is a miss, also when the size stays
echo two >"$evalDir/data"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalDir#drv.drvPath"
drvTwo=$(nix eval --raw "$evalDir#drv.drvPath")
[[ $drvTwo != "$drvPath" ]]
[[ $(NIX_ALLOW_EVAL=0 nix eval --raw "$evalDir#drv.drvPath") = "$drvTwo" ]]
echo six >"$evalDir/data"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalDir#drv.drvPath"
[[ $(nix eval --raw "$evalDir#drv.drvPath") = $(nix eval --no-eval-cache --raw "$evalDir#drv.drvPath") ]]

# Dirty trees with submodules are cached, and a submodule edit is a miss
export GIT_CONFIG_COUNT=1
export GIT_CONFIG_KEY_0=protocol.file.allow
export GIT_CONFIG_VALUE_0=always
subDir="$TEST_ROOT/eval-cache-sub"
createGitRepo "$subDir" ""
echo sub-one >"$subDir/data"
git -C "$subDir" add data
git -C "$subDir" commit -m Init
git -C "$evalDir" submodule add "$subDir" sub
git -C "$evalDir" commit -m "Add submodule"
echo three >"$evalDir/data"
subRef="git+file://$evalDir?submodules=1"
[[ $(nix eval "$subRef#sub") = '"sub-one\n"' ]]
[[ $(NIX_ALLOW_EVAL=0 nix eval "$subRef#sub") = '"sub-one\n"' ]]
nix eval "$evalDir#yes"
NIX_ALLOW_EVAL=0 nix eval "$evalDir#yes"
echo sub-two >"$evalDir/sub/data"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$subRef#sub"
[[ $(nix eval "$subRef#sub") = '"sub-two\n"' ]]
# Without submodules=1 the submodule is an empty directory, so its files are not inputs
NIX_ALLOW_EVAL=0 nix eval "$evalDir#yes"

# The recorded workdir status follows stat changes, as Git's index does
evalRef="$evalDir#drv.drvPath"
fresh() { nix eval --no-eval-cache --raw "$evalRef"; }
nix eval "$evalRef"
touch "$evalDir/data"
NIX_ALLOW_EVAL=0 nix eval "$evalRef"
# Same size and mtime, so only ctime and the racy check catch it
cp -p "$evalDir/data" "$TEST_ROOT/data-old"
echo ten >"$evalDir/data"
touch -r "$TEST_ROOT/data-old" "$evalDir/data"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalRef"
[[ $(nix eval --raw "$evalRef") = $(fresh) ]]
# A clean file changed in place
echo '# comment' >>"$evalDir/config.nix"
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalRef"
[[ $(nix eval --raw "$evalRef") = $(fresh) ]]
git -C "$evalDir" stash
expect 1 env NIX_ALLOW_EVAL=0 nix eval "$evalRef"
[[ $(nix eval --raw "$evalRef") = $(fresh) ]]
git -C "$evalDir" stash pop
git -C "$evalDir" checkout -b other
echo eleven >"$evalDir/data"
git -C "$evalDir" commit -a -m other
[[ $(nix eval --raw "$evalRef") = $(fresh) ]]
otherDrv=$(fresh)
git -C "$evalDir" checkout -
[[ $(nix eval --raw "$evalRef") = $(fresh) ]]
[[ $(fresh) != "$otherDrv" ]]
git -C "$evalDir" checkout other
[[ $(NIX_ALLOW_EVAL=0 nix eval --raw "$evalRef") = "$otherDrv" ]]
# A new commit in the submodule, recorded in the parent
git -C "$evalDir/sub" checkout data
echo sub-three >"$subDir/data"
git -C "$subDir" commit -a -m three
git -C "$evalDir/sub" pull -q
git -C "$evalDir" add sub
[[ $(nix eval "$subRef#sub") = '"sub-three\n"' ]]
git -C "$evalDir" commit -m "Update submodule"
[[ $(nix eval "$subRef#sub") = '"sub-three\n"' ]]

# A clean tree takes its ref from the record, which a branch switch to the
# same commit invalidates
git -C "$evalDir" checkout -q other
[[ $(nix flake metadata --json "$evalDir" | jq -r .locked.ref) = refs/heads/other ]]
git -C "$evalDir" checkout -q -b same-commit
[[ $(nix flake metadata --json "$evalDir" | jq -r .locked.ref) = refs/heads/same-commit ]]
git -C "$evalDir" checkout -q --detach
[[ $(nix flake metadata --json "$evalDir" | jq -r .locked.ref) = null ]]

# An eval cache hit reuses a recorded lock when locking showed nothing
recordDir="$TEST_ROOT/lock-record-flake"
depDir="$TEST_ROOT/lock-record-dep"
createGitRepo "$depDir" ""
cat >"$depDir/flake.nix" <<EOF
{ outputs = { self }: { value = 1; }; }
EOF
git -C "$depDir" add flake.nix
git -C "$depDir" commit -m "Init"

createGitRepo "$recordDir" ""
cat >"$recordDir/flake.nix" <<EOF
{
  inputs.dep.url = "git+file://$depDir";
  outputs = { self, dep }: { x = dep.value + 1; };
}
EOF
git -C "$recordDir" add flake.nix
git -C "$recordDir" commit -m "Init"
nix flake lock "$recordDir"
git -C "$recordDir" add flake.lock
git -C "$recordDir" commit -m "Lock"

[[ $(nix eval "$recordDir#x") = 2 ]]
[[ $(nix eval "$recordDir#x") = 2 ]]
nix eval --debug "$recordDir#x" 2>&1 | grepQuiet "using the recorded lock of the flake"

# A dirty edit is another tree and another answer
sed -i 's/+ 1/+ 2/' "$recordDir/flake.nix"
[[ $(nix eval "$recordDir#x" 2> /dev/null) = 3 ]]
[[ $(nix eval "$recordDir#x" 2> /dev/null) = 3 ]]
git -C "$recordDir" checkout flake.nix
[[ $(nix eval "$recordDir#x") = 2 ]]

# A lock that warns is not recorded, so the warning shows every time
sed -i 's|inputs.dep.url = .*|&\n  inputs.dep.inputs.nonexistent.follows = "";|' "$recordDir/flake.nix"
git -C "$recordDir" commit -a -m "Warn"
for i in 1 2 3; do
    nix eval --debug "$recordDir#x" 2> "$TEST_ROOT/record-err" > /dev/null
    grepQuiet "has an override for a non-existent input 'nonexistent'" "$TEST_ROOT/record-err"
    grepQuietInverse "using the recorded lock of the flake" "$TEST_ROOT/record-err"
done

# Flags that change locking bypass the record
git -C "$recordDir" revert --no-edit HEAD
nix eval "$recordDir#x" > /dev/null
nix eval --debug --override-input dep "git+file://$depDir" "$recordDir#x" 2>&1 \
    | grepQuietInverse "using the recorded lock of the flake"

# A path input is not recorded
pathDir="$TEST_ROOT/lock-record-path"
createGitRepo "$pathDir" ""
cat >"$pathDir/flake.nix" <<EOF
{
  inputs.dep.url = "path:$depDir";
  outputs = { self, dep }: { x = dep.value + 10; };
}
EOF
git -C "$pathDir" add flake.nix
git -C "$pathDir" commit -m "Init"
nix flake lock "$pathDir"
git -C "$pathDir" add flake.lock
git -C "$pathDir" commit -m "Lock"
[[ $(_NIX_TEST_BARF_ON_UNCACHEABLE='' nix eval "$pathDir#x") = 11 ]]
_NIX_TEST_BARF_ON_UNCACHEABLE='' nix eval --debug "$pathDir#x" 2>&1 | grepQuietInverse "using the recorded lock of the flake"
