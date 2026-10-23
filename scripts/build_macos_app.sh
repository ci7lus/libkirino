#!/bin/sh
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

./scripts/build_package.sh

python3 scripts/apple_consumer.py build \
  --destination macos-arm64 \
  --package .local/packages/KirinoPlayer \
  --build-root .local/build/package-consumer

echo 'Launch: open .local/build/package-consumer/xcode/Build/Products/Debug/KirinoTest.app'
