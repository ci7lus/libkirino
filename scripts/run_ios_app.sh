#!/bin/sh
set -eu

usage() {
  cat <<'EOF'
Build, install and launch KirinoTest on a physical iOS device (arm64, iOS 18.4+).

Usage:
  KIRINO_IOS_DEVICE=DEVICE_ID KIRINO_DEVELOPMENT_TEAM=TEAM_ID scripts/run_ios_app.sh
  scripts/run_ios_app.sh --device DEVICE_ID --development-team TEAM_ID [--skip-package]

  --skip-package       Reuse .local/packages/KirinoPlayer without regenerating it.
                       Native/bridge edits require regeneration.
  -h, --help           Show this help.

KIRINO_IOS_DEVICE selects the physical device when no --device argument is given.
KIRINO_DEVELOPMENT_TEAM supplies the device signing team. Arguments override
environment values. iOS Simulator is not a supported destination.

Find device IDs:      xcrun devicectl list devices
Physical devices require pairing, Developer Mode and an existing development
signing certificate/profile for io.github.ci7lus.libkirino.test.
Build logs: .local/build/package-consumer/<destination>/build.log
EOF
}

fail() {
  echo "$*" >&2
  exit 2
}

target=
team=
skip_package=no
while [ "$#" -gt 0 ]; do
  case "$1" in
    --device)
      [ "$#" -ge 2 ] && [ -n "$2" ] || fail '--device requires a device ID.'
      [ -z "$target" ] || fail 'Specify --device only once.'
      target=$2
      shift 2
      ;;
    --development-team)
      [ "$#" -ge 2 ] && [ -n "$2" ] || fail '--development-team requires a Team ID.'
      team=$2
      shift 2
      ;;
    --skip-package) skip_package=yes; shift ;;
    -h|--help) usage; exit 0 ;;
    *) fail "Unknown argument: $1. See --help." ;;
  esac
done
target=${target:-${KIRINO_IOS_DEVICE:-}}
team=${team:-${KIRINO_DEVELOPMENT_TEAM:-}}
[ -n "$target" ] || fail 'Specify --device or KIRINO_IOS_DEVICE. See --help.'
case "$target" in -*) fail 'The device ID must not be an option.' ;; esac
case "$team" in -*) fail 'The Team ID must not be an option.' ;; esac
[ -n "$team" ] || fail '--device requires --development-team or KIRINO_DEVELOPMENT_TEAM.'
destination=ios-arm64

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
if [ "$skip_package" = no ]; then
  ./scripts/build_package.sh
fi

build_root=".local/build/package-consumer/$destination"
set -- python3 scripts/apple_consumer.py build \
  --destination "$destination" \
  --package .local/packages/KirinoPlayer \
  --build-root "$build_root" \
  --development-team "$team"
echo "Building KirinoTest for $destination; log: $build_root/build.log"
"$@"

app="$PWD/$build_root/xcode/Build/Products/Debug-iphoneos/KirinoTest.app"
bundle=io.github.ci7lus.libkirino.test
xcrun devicectl device install app --device "$target" "$app"
xcrun devicectl device process launch --device "$target" --terminate-existing "$bundle"
