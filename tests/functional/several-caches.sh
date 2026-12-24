#!/usr/bin/env bash

# Substituters that are slow or don't have a path must not delay the
# others, but priorities still decide which one is used.

source common.sh

TODO_NixOS

[[ $(type -p python3) ]] || skipTest "Python is not installed"

caches=$TEST_ROOT/caches

path=$(nix-build dependencies.nix --no-out-link)
for name in first second third; do
    nix copy --to "file://$caches/$name" "$path"
done
narInfo=$(basename "$path" | cut -d - -f 1).narinfo

python3 ./several-caches-server.py "$caches" &
serverPid=$!
trap 'kill "$serverPid"' EXIT

for name in first second third; do
    for ((i = 0; i < 100; i++)); do
        [[ -e $caches/$name.port ]] && break
        kill -0 "$serverPid" || fail "the server died unexpectedly"
        sleep 0.1
    done
done

# substitute <delay of the first cache> <second> <third>
substitute() {
    local name substituters='' priority=10
    for name in first second third; do
        echo "$1" > "$caches/$name/delay"
        rm -f "$caches/$name.log"
        substituters+=" http://127.0.0.1:$(cat "$caches/$name.port")?priority=$((priority++))"
        shift
    done
    clearStore
    clearCacheCache
    timeout 60 nix-store --realise "$path" --max-jobs 0 --option substituters "$substituters" --no-require-sigs 2> "$TEST_ROOT/log"
    [[ -e $path ]]
}

copiedFrom() {
    grepQuiet "copying path '$path' from 'http://127.0.0.1:$(cat "$caches/$1.port")" "$TEST_ROOT/log"
}

# All of them have it. The others are asked because the first one is
# slow, but it's still the one that is used.
substitute 2 0 0
copiedFrom first
grepQuiet "$narInfo 200" "$caches/second.log"

# A cache that doesn't answer is not waited for if it isn't needed.
substitute 0.5 1000 1000
copiedFrom first

# After the first miss all others are asked.
rm "$caches/first/$narInfo"
substitute 0 1 0
copiedFrom second
grepQuiet "$narInfo 404" "$caches/first.log"
grepQuiet "$narInfo 200" "$caches/third.log"
