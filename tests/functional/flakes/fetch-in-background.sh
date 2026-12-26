#!/usr/bin/env bash

# `lockFlake()` fetches several inputs at the same time. Apart from the time it takes, nobody should notice.

source ./common.sh

clearStore
rm -rf "$TEST_HOME/.cache"

dir=$TEST_ROOT/inputs
flakeDir=$TEST_ROOT/flake
mkdir -p "$dir" "$flakeDir"

names=(a b c d e f g h)

for i in "${names[@]}"; do
    mkdir "$dir/$i"
    echo "{ outputs = _: { name = \"$i\"; }; }" > "$dir/$i/flake.nix"
    tar -C "$dir" -czf "$dir/$i.tar.gz" "$i"
done

writeFlake() {
    {
        echo "{"
        for i in "$@"; do
            echo "  inputs.$i.url = \"file://$dir/$i.tar.gz\";"
        done
        echo "  inputs.again.url = \"file://$dir/h.tar.gz\";"
        echo "  inputs.source = { url = \"file://$dir/a.tar.gz?x=1\"; flake = false; };"
        echo "  outputs = inputs: { names = map (i: inputs.\${i}.name) [ $(printf '"%s" ' "$@")\"again\" ]; };"
        echo "}"
    } > "$flakeDir/flake.nix"
}

writeFlake "${names[@]}"

# Every fetch takes a second longer now, so this would take ten seconds one after another.
SECONDS=0
_NIX_TEST_CONCURRENT_FETCHES=1 nix flake lock "path:$flakeDir" 2> "$TEST_ROOT/log"
(( SECONDS < 8 ))

# The messages come in the order of the inputs, and `again` is the same as `h`.
diff <(sed -n "s|^unpacking 'file://$dir/\(.\).tar.gz.*|\1|p" "$TEST_ROOT/log") <(printf '%s\n' a h b c d e f g a)

[[ $(jq -r '.nodes.root.inputs | keys | join(" ")' "$flakeDir/flake.lock") = "a again b c d e f g h source" ]]
[[ $(nix eval --json "path:$flakeDir#names") = '["a","b","c","d","e","f","g","h","h"]' ]]

# The lock file doesn't depend on what is cached.
mv "$flakeDir/flake.lock" "$TEST_ROOT/flake.lock"
nix flake lock "path:$flakeDir"
cmp "$flakeDir/flake.lock" "$TEST_ROOT/flake.lock"

# Only the first error is shown, and nothing about the inputs after it.
clearStore
rm -rf "$TEST_HOME/.cache" "$flakeDir/flake.lock" "$dir"/{c,e}.tar.gz
expectStderr 1 nix flake lock "path:$flakeDir" > "$TEST_ROOT/log"
grepQuiet "while updating the flake input 'c'" "$TEST_ROOT/log"
grepQuiet "$dir/c.tar.gz.* does not exist" "$TEST_ROOT/log"
grepQuietInverse "e.tar.gz" "$TEST_ROOT/log"
diff <(sed -n "s|^unpacking 'file://$dir/\(.\).tar.gz.*|\1|p" "$TEST_ROOT/log") <(printf '%s\n' a h b)
[[ ! -e $flakeDir/flake.lock ]]

# The same if the input itself is broken.
echo "broken" > "$dir/c/flake.nix"
tar -C "$dir" -czf "$dir/c.tar.gz" c
expectStderr 1 nix flake lock "path:$flakeDir" > "$TEST_ROOT/log"
grepQuiet "while updating the flake input 'c'" "$TEST_ROOT/log"
grepQuietInverse "e.tar.gz" "$TEST_ROOT/log"
