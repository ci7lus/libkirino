#!/bin/sh
# Recreate the local macOS package and build the example app.
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

# Reuse dependencies only when their destination, lock, patches and files match.
if python3 - <<'PY'
from pathlib import Path
import sys

sys.path.insert(0, 'scripts')
from apple_consumer import verify_prefix

try:
    verify_prefix(Path('.local/prefix/macos-arm64'), 'macos-arm64')
except (FileNotFoundError, ValueError) as error:
    print(f'Rebuilding missing or stale macOS dependencies: {error}', file=sys.stderr)
    sys.exit(10)
PY
then
  :
else
  status=$?
  [ "$status" -eq 10 ] || exit "$status"
  rm -rf .local/prefix/macos-arm64
  python3 scripts/dependencies.py build --destination macos-arm64 --verify
fi

# Keep the existing package until dependencies are ready, and retain Xcode cache.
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
