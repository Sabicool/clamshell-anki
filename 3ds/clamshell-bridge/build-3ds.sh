#!/usr/bin/env bash
# Builds libclamshell_bridge.a for the 3DS with the same toolchain and flags as
# Alex Molina's Anki 3DS app (3ds/app/build.sh). Output: out/3ds/clamshell-bridge/
set -euo pipefail
cd "$(dirname "$0")/../.."
source 3ds/toolchain.sh
python3 3ds/prepare-coarsetime.py
export CARGO_TARGET_DIR="$PWD/out/3ds/collection-target"
export RUSTFLAGS="$CARGO_TARGET_ARMV6K_NINTENDO_3DS_RUSTFLAGS"
export CC_armv6k_nintendo_3ds="$PWD/3ds/cc.sh"
export LIBSQLITE3_FLAGS="-DSQLITE_OS_OTHER=1 -DSQLITE_TEMP_STORE=3"
export PROTOC_BINARY="$(command -v protoc)"
cargo +"$ANKI_3DS_RUST_TOOLCHAIN" build -Z build-std=std,panic_abort --target armv6k-nintendo-3ds \
    --manifest-path 3ds/clamshell-bridge/Cargo.toml --release "$@"
mkdir -p out/3ds/clamshell-bridge
cp "$CARGO_TARGET_DIR/armv6k-nintendo-3ds/release/libclamshell_bridge.a" out/3ds/clamshell-bridge/
ls -la out/3ds/clamshell-bridge/
