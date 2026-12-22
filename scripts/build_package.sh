#!/bin/sh
set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

package_prefix() {
  case "$1" in
    macos-*) echo ".local/prefix/package-media-extension/$1" ;;
    *) echo ".local/prefix/video-owned/$1" ;;
  esac
}
destinations=$(python3 - <<'PY'
import sys

sys.path.insert(0, 'scripts')
from dependencies import DESTINATIONS

print(*DESTINATIONS)
PY
)

for destination in $destinations; do
  prefix=$(package_prefix "$destination")
  set --
  case "$destination" in macos-*) set -- --app-extension ;; esac
  if python3 - "$prefix" "$destination" <<'PY'
from pathlib import Path
import sys

sys.path.insert(0, 'scripts')
from apple_consumer import verify_prefix

prefix, destination = Path(sys.argv[1]), sys.argv[2]
try:
    verify_prefix(prefix, destination, media_extension=destination.startswith('macos-'))
    import json
    if json.loads((prefix / 'manifest.json').read_text())['identity'].get('debug_symbols') is not True:
        raise ValueError('dependency prefix with dSYMs required')
except (FileNotFoundError, ValueError) as error:
    print(f'Rebuilding missing or stale {destination} dependencies: {error}', file=sys.stderr)
    if not prefix.resolve().is_relative_to(Path.cwd().resolve() / '.local'):
        print(f'{prefix} resolves outside this checkout; refusing to replace it', file=sys.stderr)
        sys.exit(11)
    sys.exit(10)
PY
  then
    :
  else
    status=$?
    [ "$status" -eq 10 ] || exit "$status"
    rm -rf "$prefix"
    python3 scripts/dependencies.py build --destination "$destination" --prefix "$prefix" --verify "$@"
  fi
done

rm -rf .local/packages/KirinoPlayer

set --
for destination in $destinations; do
  set -- "$@" --prefix "$destination=$(package_prefix "$destination")"
done
python3 scripts/apple_package.py "$@" \
  --output .local/packages/KirinoPlayer \
  --build-root .local/build/package
