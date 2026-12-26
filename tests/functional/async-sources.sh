#!/usr/bin/env bash

# Sources are written to the store in the background. Test that whoever
# reads them waits for that.

source common.sh

TODO_NixOS

clearStoreIfPossible

src=$TEST_ROOT/src
mkdir -p "$src/dir"
echo '"imported"' > "$src/dir/default.nix"
echo unwanted > "$src/dir/unwanted"

evaluate() {
    nix-instantiate --eval --strict --read-write-mode --expr "$1" "${@:2}"
}

for i in $(seq 3); do
    # Don't let the previous iteration's paths make this one pass.
    echo "$i" > "$src/dir/n"

    # The path must be there when the evaluation has finished,
    path=$(evaluate "\"\${$src/dir}\"" | tr -d '"')
    [[ $(cat "$path/n") = "$i" ]]

    # and before it is used in the same evaluation, with a context
    echo "$i a" > "$src/dir/n"
    [[ $(evaluate "builtins.readFile \"\${$src/dir}/n\"") = "\"$i a\\n\"" ]]
    echo "$i b" > "$src/dir/n"
    [[ $(evaluate "import (builtins.filterSource (p: t: baseNameOf p != \"unwanted\") $src/dir)") = '"imported"' ]]

    # or without one.
    echo "$i c" > "$src/dir/n"
    [[ $(evaluate "builtins.readFile (builtins.unsafeDiscardStringContext \"\${$src/dir}/n\")") = "\"$i c\\n\"" ]]
    echo "$i d" > "$src/dir/n"
    [[ $(evaluate "builtins.attrNames (builtins.readDir (builtins.unsafeDiscardStringContext (builtins.filterSource (p: t: baseNameOf p != \"unwanted\") $src/dir)))") = '[ "default.nix" "n" ]' ]]
    echo "$i e" > "$src/dir/n"
    [[ $(evaluate "builtins.pathExists (builtins.unsafeDiscardStringContext \"\${$src/dir}/n\")") = true ]]

    # Filtering a path hashes it first if its name is needed.
    echo "$i f" > "$src/dir/n"
    evaluate "builtins.filterSource (p: t: true) (builtins.filterSource (p: t: baseNameOf p != \"unwanted\") $src/dir)"

    # Search paths
    echo "$i g" > "$src/dir/n"
    [[ $(evaluate "import (builtins.findFile [ { prefix = \"a\"; path = builtins.unsafeDiscardStringContext \"\${$src/dir}\"; } ] \"a/default.nix\")") = '"imported"' ]]

    # Symlinks to the source from elsewhere
    echo "$i h" > "$src/dir/n"
    path=$(nix eval --read-only --impure --raw --store "dummy://?store=$NIX_STORE_DIR" --expr "\"\${$src/dir}\"")
    [[ ! -e $path ]]
    ln -sfn "$path" "$TEST_ROOT/link"
    [[ $(evaluate "builtins.seq \"\${$src/dir}\" (builtins.pathExists $TEST_ROOT/link/n)") = true ]]

    # Programs
    mkdir -p "$TEST_ROOT/app/dir"
    printf '#!%s\necho hello %s\n' "$SHELL" "$i" > "$TEST_ROOT/app/dir/run"
    chmod +x "$TEST_ROOT/app/dir/run"
    echo "{ outputs = _: { apps.$system.default = { type = \"app\"; program = \"\${./dir}/run\"; }; }; }" > "$TEST_ROOT/app/flake.nix"
    [[ $(nix run "path:$TEST_ROOT/app") = "hello $i" ]]
done

# Derivations refer to sources.
drv=$(nix-instantiate --expr "derivation { name = \"foo\"; system = \"$system\"; builder = \"/bin/sh\"; src = $src/dir; }")
nix-store --query --references "$drv" | grepQuiet -- '-dir$'

# The filter is called once for each file, even if the source is so big
# that it's read twice.
dd if=/dev/zero of="$src/dir/big" bs=1M count=5 2> /dev/null
for i in 1 2; do
    [[ $(evaluate "builtins.filterSource (p: t: builtins.trace \"filter \${baseNameOf p}\" (baseNameOf p != \"unwanted\")) $src/dir" 2>&1 >/dev/null | grep -c "filter big") = 1 ]]
done

# Errors are not lost, even if nothing else depends on the source.
for i in $(seq 5); do
    echo "$i" > "$src/dir/n"
    expectStderr 1 nix-instantiate --eval --read-write-mode --eval-store dummy:// --expr "\"\${$src/dir}\"" \
        | grepQuiet "is not supported by store 'dummy://'"
    expectStderr 1 nix eval --impure --raw --store dummy:// --expr "\"\${$src/dir}\"" \
        | grepQuiet "is not supported by store 'dummy://'"
done

# Flakes are evaluated while their source is still being written. It's big,
# so that this takes a while.
flake=$TEST_ROOT/pending
mkdir -p "$flake/dir"
ln -s text "$flake/dir/link"
dd if=/dev/urandom of="$flake/big" bs=1M count=30 2> /dev/null
cat > "$flake/flake.nix" <<EOF
{
  outputs = { self }: {
    read = map builtins.readFile [ ./dir/text ./dir/link "\${self}/dir/text" (builtins.unsafeDiscardStringContext "\${self}/dir/link") ];
    types = [ (builtins.readDir ./dir) (builtins.readFileType ./dir) ];
    exists = map builtins.pathExists [ ./dir/link ./dir/nothing "\${self}/nothing/text" ];
    missing = builtins.readFile ./dir/nothing;
    path = self.outPath;
    drv = derivation { name = "d"; system = "x"; builder = "/bin/sh"; args = [ self ]; };
  };
}
EOF
for i in $(seq 3); do
    echo "$i" > "$flake/dir/text"
    [[ $(nix eval --json "path:$flake#read" | jq -c .) = "[\"$i\\n\",\"$i\\n\",\"$i\\n\",\"$i\\n\"]" ]]
    echo "$i a" > "$flake/dir/text"
    [[ $(nix eval --json "path:$flake#types" | jq -c .) = '[{"link":"symlink","text":"regular"},"directory"]' ]]
    echo "$i b" > "$flake/dir/text"
    [[ $(nix eval --json "path:$flake#exists") = '[true,false,false]' ]]
    echo "$i c" > "$flake/dir/text"
    expectStderr 1 nix eval "path:$flake#missing" | grepQuiet "/dir/nothing' does not exist"

    # The source is there when the command has finished.
    echo "$i d" > "$flake/dir/text"
    path=$(nix eval --raw "path:$flake#path")
    [[ $(cat "$path/dir/text") = "$i d" ]]
    echo "$i e" > "$flake/dir/text"
    path=$(nix flake metadata --json "path:$flake" | jq -r .path)
    [[ $(cat "$path/dir/text") = "$i e" ]]
    echo "$i f" > "$flake/dir/text"
    drv=$(nix path-info --derivation "path:$flake#drv")
    nix-store --query --references "$drv" | grepQuiet -- '-source$'
done

# Without a daemon, the error is the same as if we had waited for it.
echo x > "$flake/dir/text"
NIX_REMOTE=daemon NIX_DAEMON_SOCKET_PATH=$TEST_ROOT/nothing expectStderr 1 nix eval "path:$flake#read" \
    | grepQuiet "cannot connect to socket"

# An evaluation that fails still writes what it has queued.
flake=$TEST_ROOT/flake
mkdir -p "$flake/src"
for i in $(seq 200); do
    head -c 100000 /dev/zero | tr '\0' x > "$flake/src/$i"
    echo "$i" >> "$flake/src/$i"
done
cat > "$flake/flake.nix" <<EOF
{
  outputs = _: rec {
    ok = map (i: (derivation { name = "d"; system = "x"; builder = "/bin/sh"; src = "\${./src + "/\${toString (i + 1)}"}"; }).drvPath) (builtins.genList (x: x) 200);
    bad = builtins.deepSeq ok (throw "expected");
  };
}
EOF
nix eval --json "path:$flake#ok" | jq -r '.[]' > "$TEST_ROOT/drvs"
clearStoreIfPossible
expectStderr 1 nix eval --no-eval-cache "path:$flake#bad" | grepQuiet "expected"
xargs nix-store --check-validity < "$TEST_ROOT/drvs"
