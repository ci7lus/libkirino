#!/bin/sh
# Recreate the local macOS package and build the example app.
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

# Keep the dependency prefix and consumer's incremental Xcode build cache.
rm -rf .local/packages/KirinoPlayer .local/build/package

python3 scripts/apple_package.py \
  --prefix macos-arm64=.local/prefix/macos-arm64 \
  --output .local/packages/KirinoPlayer \
  --build-root .local/build/package

python3 scripts/apple_consumer.py build \
  --destination macos-arm64 \
  --package .local/packages/KirinoPlayer \
  --build-root .local/build/package-consumer

echo 'Launch: open .local/build/package-consumer/xcode/Build/Products/Debug/KirinoTest.app'
