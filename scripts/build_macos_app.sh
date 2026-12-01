#!/bin/sh
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

destination=${1:-macos-arm64}
case "$destination" in
  macos-arm64) build_root=.local/build/package-consumer ;;
  macos-x86_64) build_root=.local/build/package-consumer/macos-x86_64 ;;
  *) echo "Usage: $0 [macos-arm64|macos-x86_64]" >&2; exit 2 ;;
esac

./scripts/build_package.sh

python3 scripts/apple_consumer.py build \
  --destination "$destination" \
  --package .local/packages/KirinoPlayer \
  --build-root "$build_root"

echo "Launch: open $build_root/xcode/Build/Products/Debug/KirinoTest.app"
