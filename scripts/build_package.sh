#!/bin/sh
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

for destination in macos-arm64 ios-arm64 ios-simulator-arm64; do
  if python3 - "$destination" <<'PY'
from pathlib import Path
import sys

sys.path.insert(0, 'scripts')
from apple_consumer import verify_prefix

destination = sys.argv[1]
try:
    verify_prefix(Path('.local/prefix') / destination, destination)
except (FileNotFoundError, ValueError) as error:
    print(f'Rebuilding missing or stale {destination} dependencies: {error}', file=sys.stderr)
    sys.exit(10)
PY
  then
    :
  else
    status=$?
    [ "$status" -eq 10 ] || exit "$status"
    rm -rf ".local/prefix/$destination"
    python3 scripts/dependencies.py build --destination "$destination" --verify
  fi
done

rm -rf .local/packages/KirinoPlayer .local/build/package

python3 scripts/apple_package.py \
  --prefix macos-arm64=.local/prefix/macos-arm64 \
  --prefix ios-arm64=.local/prefix/ios-arm64 \
  --prefix ios-simulator-arm64=.local/prefix/ios-simulator-arm64 \
  --output .local/packages/KirinoPlayer \
  --build-root .local/build/package
