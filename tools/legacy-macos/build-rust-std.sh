#!/bin/bash
# Builds a Rust std for x86_64-apple-darwin with a deployment target below
# rustc's 10.12 floor. For 10.6, TLS is emulated (-Ztls-model=emulated)
# because 10.6 has no dyld TLS support; 10.7+ use native TLS. The result is
# installed as a custom sysroot that the rustc wrapper (rustc-emutls /
# rustc-legacy) passes to rustc via --sysroot, so every crate in the build
# compiles and links against the same std.
#
# Usage: tools/legacy-macos/build-rust-std.sh [macos-version]
set -e

ROOT="$(cd "$(dirname "$0")" && pwd)"
MACOS_VERSION="${1:-10.6}"
if [ "$MACOS_VERSION" = "10.6" ]; then
  SYSROOT="$ROOT/dist/rust-sysroot"
  TLS_FLAGS="-Ztls-model=emulated"
  WRAPPER="$ROOT/rustc-emutls"
else
  SYSROOT="$ROOT/dist/rust-sysroot-${MACOS_VERSION}"
  TLS_FLAGS=""
  WRAPPER="$ROOT/rustc-legacy-${MACOS_VERSION}"
fi
# Resolve the toolchain the build actually compiles with: the wrappers
# (rustc-emutls / rustc-legacy-*) run the project's active rustup toolchain,
# and a std built by any other rustc fails every crate link (E0463).
RUSTC_BIN="$(cd "$ROOT/../.." && rustup which rustc 2>/dev/null || true)"
TOOLCHAIN="${RUSTC_BIN:+$(dirname "$(dirname "$RUSTC_BIN")")}"
TOOLCHAIN="${TOOLCHAIN:-$HOME/.rustup/toolchains/stable-aarch64-apple-darwin}"

[ -x "$TOOLCHAIN/bin/rustc" ] || {
  echo "toolchain not found: $TOOLCHAIN" >&2
  exit 1
}
[ -d "$TOOLCHAIN/lib/rustlib/src/rust/library" ] || {
  echo "rust-src component not installed (rustup component add rust-src)" >&2
  exit 1
}

WORK="$(mktemp -d "${TMPDIR:-/tmp}/rust-std-legacy.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/src"
cat > "$WORK/Cargo.toml" <<EOF
[package]
name = "rust-std-host"
version = "0.0.0"
edition = "2021"

[workspace]
EOF
# A lib, so nothing links an executable (the link would fail without the
# emutls runtime, which only the Firefox build provides).
echo 'pub fn host() {}' > "$WORK/src/lib.rs"

mkdir -p "$SYSROOT/lib/rustlib"
# The x86_64 std is absent until `rustup target add x86_64-apple-darwin`;
# -Zbuild-std replaces its contents below anyway, so an empty skeleton
# suffices when the toolchain does not ship it.
for d in aarch64-apple-darwin x86_64-apple-darwin; do
  rm -rf "$SYSROOT/lib/rustlib/$d"
  if [ -d "$TOOLCHAIN/lib/rustlib/$d" ]; then
    cp -R "$TOOLCHAIN/lib/rustlib/$d" "$SYSROOT/lib/rustlib/$d"
  else
    mkdir -p "$SYSROOT/lib/rustlib/$d/lib"
  fi
done

cd "$WORK"
# embed-bitcode: Firefox links gkrust with LTO, which needs bitcode in the
# sysroot rlibs.
STD_FLAGS="$TLS_FLAGS -Cembed-bitcode=yes"

# Pass 1 (default unwind profile): std and panic_unwind with the unwind
# strategy, for rustc's default -Cpanic=unwind builds.
RUSTC_BOOTSTRAP=1 RUSTFLAGS="$STD_FLAGS" \
  "$TOOLCHAIN/bin/cargo" build \
  --release -Z build-std=std,panic_abort,panic_unwind \
  --target x86_64-apple-darwin --message-format=json-render-diagnostics \
  > "$WORK/artifacts.jsonl"

# The Firefox build compiles with -Cpanic=abort, which needs a panic_abort
# crate carrying that strategy. Compiled manually against this sysroot's
# core so the crate hashes stay consistent.
SYSROOT_LIB="$SYSROOT/lib/rustlib/x86_64-apple-darwin/lib"
rm -rf "$SYSROOT_LIB"
mkdir -p "$SYSROOT_LIB"
# Cargo does not keep intermediate artifacts at a stable path (newer
# versions move them out of target/<triple>/<profile>/deps), so take each
# rlib's location from cargo's own artifact messages.
python3 - "$WORK/artifacts.jsonl" > "$WORK/rlibs.txt" <<'PY'
import json, sys
for line in open(sys.argv[1]):
    msg = json.loads(line)
    if msg.get("reason") != "compiler-artifact":
        continue
    if msg["target"]["name"] == "rust-std-host":
        continue
    for path in msg["filenames"]:
        # Only the target's units belong in the sysroot; host build
        # dependencies land outside target/<triple>/.
        if path.endswith(".rlib") and "/x86_64-apple-darwin/" in path:
            print(path)
PY
[ -s "$WORK/rlibs.txt" ] || {
  echo "cargo reported no rlibs; artifacts seen:" >&2
  python3 -c '
import json, sys
for line in open(sys.argv[1]):
    msg = json.loads(line)
    if msg.get("reason") == "compiler-artifact":
        print("  " + msg["target"]["name"] + ": " + " ".join(msg["filenames"]), file=sys.stderr)
' "$WORK/artifacts.jsonl"
  exit 1
}
while IFS= read -r rlib; do
  cp "$rlib" "$SYSROOT_LIB/"
done < "$WORK/rlibs.txt"
CORE_RLIB="$(ls "$SYSROOT_LIB"/libcore-*.rlib | head -1)"
ALLOC_RLIB="$(ls "$SYSROOT_LIB"/liballoc-*.rlib | head -1)"
PANIC_ABORT="$TOOLCHAIN/lib/rustlib/src/rust/library/panic_abort"
EDITION="$(sed -n 's/^edition *= *"\([^"]*\)"/\1/p' "$PANIC_ABORT/Cargo.toml")"
rm -f "$SYSROOT_LIB"/libpanic_abort-*.rlib
# panic_abort uses alloc and its declared edition on newer toolchains; both
# are harmless on the older ones that only need core.
RUSTC_BOOTSTRAP=1 "$WRAPPER" --crate-name panic_abort \
  --crate-type rlib -Cpanic=abort -Copt-level=2 $TLS_FLAGS \
  -Cembed-bitcode=yes --target=x86_64-apple-darwin \
  ${EDITION:+--edition="$EDITION"} \
  --extern core="$CORE_RLIB" --extern alloc="$ALLOC_RLIB" \
  "$PANIC_ABORT/src/lib.rs" \
  -o "$SYSROOT_LIB/libpanic_abort-abort.rlib"

rm -f "$SYSROOT/lib/rustlib/x86_64-apple-darwin/lib/librust_std_host"*.rlib
echo "Wrote $SYSROOT/lib/rustlib/x86_64-apple-darwin/lib:"
ls "$SYSROOT/lib/rustlib/x86_64-apple-darwin/lib/"
