#!/bin/sh
set -eu

usage() {
  cat <<'EOF'
Build, install and launch KirinoTest on iOS (arm64, iOS 18.4+).

Usage:
  KIRINO_IOS_DEVICE=DEVICE_ID KIRINO_DEVELOPMENT_TEAM=TEAM_ID scripts/run_ios_app.sh
  scripts/run_ios_app.sh --device DEVICE_ID --development-team TEAM_ID [--skip-package]
  scripts/run_ios_app.sh --simulator SIMULATOR_UUID [--skip-package]

  --skip-package       Reuse .local/packages/KirinoPlayer without regenerating it.
                       Native/bridge edits require regeneration.
  -h, --help           Show this help.

KIRINO_IOS_DEVICE selects the physical device when no target argument is given.
KIRINO_DEVELOPMENT_TEAM supplies the device signing team. Arguments override
environment values. Simulator runs ignore both environment variables.

Find device IDs:      xcrun devicectl list devices
Find Simulator UUIDs: xcrun simctl list devices available
Physical devices require pairing, Developer Mode and an existing development
signing certificate/profile for io.github.ci7lus.libkirino.test.
Build logs: .local/build/package-consumer/<destination>/build.log
EOF
}

fail() {
  echo "$*" >&2
  exit 2
}

mode=
target=
team=
skip_package=no
while [ "$#" -gt 0 ]; do
  case "$1" in
    --device|--simulator)
      [ "$#" -ge 2 ] && [ -n "$2" ] || fail "$1 requires a device ID."
      [ -z "$mode" ] || fail 'Choose exactly one --device or --simulator.'
      mode=$1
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
if [ -z "$mode" ] && [ -n "${KIRINO_IOS_DEVICE:-}" ]; then
  mode=--device
  target=$KIRINO_IOS_DEVICE
fi
if [ "$mode" = --device ]; then
  team=${team:-${KIRINO_DEVELOPMENT_TEAM:-}}
fi
[ -n "$mode" ] || fail 'Specify --device or --simulator. See --help.'
case "$target" in -*) fail 'The target ID must not be an option.' ;; esac
case "$team" in -*) fail 'The Team ID must not be an option.' ;; esac
if [ "$mode" = --device ]; then
  [ -n "$team" ] || fail '--device requires --development-team or KIRINO_DEVELOPMENT_TEAM.'
  destination=ios-arm64
  sdk=iphoneos
else
  [ -z "$team" ] || fail '--development-team is only used with --device.'
  destination=ios-simulator-arm64
  sdk=iphonesimulator
fi

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
if [ "$skip_package" = no ]; then
  ./scripts/build_package.sh
fi

build_root=".local/build/package-consumer/$destination"
set -- python3 scripts/apple_consumer.py build \
  --destination "$destination" \
  --package .local/packages/KirinoPlayer \
  --build-root "$build_root"
if [ "$mode" = --device ]; then
  set -- "$@" --development-team "$team"
fi
echo "Building KirinoTest for $destination; log: $build_root/build.log"
"$@"

app="$PWD/$build_root/xcode/Build/Products/Debug-$sdk/KirinoTest.app"
bundle=io.github.ci7lus.libkirino.test
if [ "$mode" = --device ]; then
  xcrun devicectl device install app --device "$target" "$app"
  xcrun devicectl device process launch --device "$target" --terminate-existing "$bundle"
else
  xcrun simctl bootstatus "$target" -b
  open -a Simulator --args -CurrentDeviceUDID "$target"
  xcrun simctl install "$target" "$app"
  xcrun simctl launch --terminate-running-process "$target" "$bundle"
fi
