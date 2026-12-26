#!/usr/bin/env bash

source common.sh

# shellcheck disable=SC2016
outPath1=$(echo 'with import '"${config_nix}"'; mkDerivation { name = "foo1"; builder = builtins.toFile "builder" "mkdir $out; echo hello > $out/foo"; }' | nix-build - --no-out-link --auto-optimise-store)
# shellcheck disable=SC2016
outPath2=$(echo 'with import '"${config_nix}"'; mkDerivation { name = "foo2"; builder = builtins.toFile "builder" "mkdir $out; echo hello > $out/foo"; }' | nix-build - --no-out-link --auto-optimise-store)

TODO_NixOS # ignoring the client-specified setting 'auto-optimise-store', because it is a restricted setting and you are not a trusted user
  # TODO: only continue when trusted user or root

inode1="$(stat --format=%i "$outPath1"/foo)"
inode2="$(stat --format=%i "$outPath2"/foo)"
if [ "$inode1" != "$inode2" ]; then
    fail "inodes do not match"
fi

nlink="$(stat --format=%h "$outPath1"/foo)"
if [ "$nlink" != 3 ]; then
    fail "link count incorrect"
fi

# shellcheck disable=SC2016
outPath3=$(echo 'with import '"${config_nix}"'; mkDerivation { name = "foo3"; builder = builtins.toFile "builder" "mkdir $out; echo hello > $out/foo"; }' | nix-build - --no-out-link)

inode3="$(stat --format=%i "$outPath3"/foo)"
if [ "$inode1" = "$inode3" ]; then
    fail "inodes match unexpectedly"
fi

# XXX: This should work through the daemon too
NIX_REMOTE="" nix-store --optimise

inode1="$(stat --format=%i "$outPath1"/foo)"
inode3="$(stat --format=%i "$outPath3"/foo)"
if [ "$inode1" != "$inode3" ]; then
    fail "inodes do not match"
fi

# shellcheck disable=SC2016
outPath4=$(echo 'with import '"${config_nix}"'; mkDerivation { name = "foo4"; builder = builtins.toFile "builder" "mkdir $out; echo hello > $out/foo"; }' | nix-build - --no-out-link)

NIX_REMOTE="" nix store optimise

inode1="$(stat --format=%i "$outPath1"/foo)"
inode4="$(stat --format=%i "$outPath4"/foo)"
if [ "$inode1" != "$inode4" ]; then
    fail "inodes do not match"
fi

# alias of optimise
if ! NIX_REMOTE="" nix store optimize; then
    fail "nix store optimize alias is not present"
fi

nix-store --gc

if [ -n "$(ls "$NIX_STORE_DIR"/.links)" ]; then
    fail ".links directory not empty after GC"
fi

# While a path is being substituted, files that are known already are linked instead of written.
# shellcheck disable=SC2016
builder='mkdir $out; echo hello > $out/foo; echo hello > $out/exe; chmod +x $out/exe; ln -s foo $out/link; for i in $(seq 200000); do echo $i-0123456789; done > $out/large'
substituted=()
for name in sub1 sub2; do
    # shellcheck disable=SC2016
    substituted+=("$(echo 'with import '"${config_nix}"'; { name, builder }: mkDerivation { inherit name; builder = builtins.toFile "builder" builder; }' | nix-build - --no-out-link --argstr name "$name" --argstr builder "$builder")")
done
narHashes=$(nix path-info --json "${substituted[@]}" | jq -c '[.. | .narHash? // empty] | sort')
rm -rf "$cacheDir"
nix copy --to "file://$cacheDir" "${substituted[@]}"
clearStore

substitute() {
    nix-store --realise "$@" --auto-optimise-store --option substituters "file://$cacheDir" --no-require-sigs
}

checkLinked() {
    nix store verify --no-trust "${substituted[@]}"
    [[ $(nix path-info --json "${substituted[@]}" | jq -c '[.. | .narHash? // empty] | sort') = "$narHashes" ]]
    for file in foo exe link large; do
        [[ $(stat --format=%i:%h "${substituted[0]}/$file") = "$(stat --format=%i:3 "${substituted[1]}/$file")" ]] || fail "$file is not linked"
    done
    [[ $(stat --format=%a "${substituted[0]}/foo") = 444 ]]
    [[ $(stat --format=%a "${substituted[0]}/exe") = 555 ]]
    [[ -z $(find "$NIX_STORE_DIR" -maxdepth 1 -name 'tmp-*') ]]
}

substitute "${substituted[0]}"
substitute "${substituted[1]}"
checkLinked

# A damaged entry of `.links` is not used.
nix-store --delete "${substituted[1]}"
link=$(find "$NIX_STORE_DIR/.links" -inum "$(stat --format=%i "${substituted[0]}/foo")")
rm -f "$link"
echo "something else" > "$link"
chmod 444 "$link"
substitute "${substituted[1]}"
[[ $(cat "${substituted[1]}/foo") = hello ]]
nix-store --delete "${substituted[0]}"
substitute "${substituted[0]}"
checkLinked

# Nothing stays behind if the archive is damaged.
nix-store --delete "${substituted[@]}"
nix-store --gc
[[ -z $(ls "$NIX_STORE_DIR/.links") ]]
narInfo=$cacheDir/$(basename "${substituted[0]}" | cut -c1-32).narinfo
sed -i "s|^NarHash: .*|NarHash: $(nix hash file --type sha256 --base32 "$narInfo" | sed 's/^/sha256:/')|" "$narInfo"
clearCacheCache
expectStderr 1 substitute "${substituted[0]}" | grepQuiet "hash mismatch"
[[ -z $(ls "$NIX_STORE_DIR/.links") ]]
[[ ! -e ${substituted[0]} ]]

# The files of a new output are linked before it is registered, by several threads if there are many.
clearStore
# shellcheck disable=SC2016
builder='mkdir $out; cd $out
    for d in $(seq 40); do mkdir d$d; for f in $(seq 20); do echo $((f * d % 50)) > d$d/f$f; ln -s $((f * d % 50)) d$d/l$f; done; done
    mkdir modes modes/dir; echo 1 > modes/exe; chmod 755 modes/exe; echo 1 > modes/f; chmod 000 modes/f; ln modes/f modes/hard; echo 1 > modes/dir/f; chmod 000 modes/dir
    head -c 100000 /dev/zero > large; echo tmp > .tmp-link'
outputs=()
for name in plain linked1 linked2; do
    # shellcheck disable=SC2016
    outputs+=("$(echo 'with import '"${config_nix}"'; { name, builder }: mkDerivation { inherit name; builder = builtins.toFile "builder" builder; }' | nix-build - --no-out-link --argstr name "$name" --argstr builder "$builder" "$([[ $name = plain ]] && echo --no-auto-optimise-store || echo --auto-optimise-store)")")
done
nix store verify --no-trust "${outputs[@]}"
[[ $(nix path-info --json "${outputs[@]}" | jq '[.. | .narHash? // empty] | unique | length') = 1 ]]
[[ $(find "${outputs[0]}" -type f -links 1 | wc -l) -gt 800 ]]
[[ -z $(find "${outputs[@]:1}" -type f -links -3) ]] || fail "not all files are linked"
[[ -z $(find "${outputs[@]}" -type d ! -perm 555) ]]
[[ -z $(find "${outputs[@]}" -type f ! -perm 444 ! -perm 555) ]]
[[ $(find "${outputs[@]}" -exec stat --format=%Y {} + | sort -u) = 1 ]]
[[ -x ${outputs[1]}/modes/exe && ! -x ${outputs[1]}/modes/f ]]
