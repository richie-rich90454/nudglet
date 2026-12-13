#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: prepare-flatpak-prefix.sh INSTALLED_PREFIX

Create packaging/linux/flatpak-prefix.tar.gz from a Linux CMake install prefix.
The destination archive must not already exist.
EOF
}

if (($# != 1)) || [[ "$1" == --help || "$1" == -h ]]; then
  usage
  if (($# == 1)) && [[ "$1" == --help || "$1" == -h ]]; then
    exit 0
  fi
  exit 2
fi

prefix="$1"
if [[ ! -d "$prefix" ]]; then
  printf 'Install prefix is not a directory: %s\n' "$prefix" >&2
  exit 2
fi
prefix="$(cd -- "$prefix" && pwd -P)"
for executable in Nudglet nudglet; do
  if [[ ! -f "$prefix/bin/$executable" || ! -x "$prefix/bin/$executable" ]]; then
    printf 'Install prefix is missing executable bin/%s: %s\n' "$executable" "$prefix" >&2
    exit 2
  fi
done

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repository_root="$(cd -- "$script_dir/../.." && pwd -P)"
package_assets="$repository_root/packaging/linux"
archive="$package_assets/flatpak-prefix.tar.gz"
if [[ -e "$archive" || -L "$archive" ]]; then
  printf 'Refusing to replace existing Flatpak input archive: %s\n' "$archive" >&2
  exit 2
fi

temporary_root="$(mktemp -d "$package_assets/.flatpak-prefix.XXXXXX")"
cleanup() {
  case "$temporary_root" in
    "$package_assets"/.flatpak-prefix.*) rm -rf -- "$temporary_root" ;;
    *) printf 'Refusing to remove unexpected temporary path: %s\n' "$temporary_root" >&2; return 1 ;;
  esac
}
trap cleanup EXIT

staged_tree="$temporary_root/flatpak-input"
mkdir -p -- "$staged_tree"
for directory in bin lib lib64 share; do
  if [[ -e "$prefix/$directory" ]]; then
    cp -a -- "$prefix/$directory" "$staged_tree/"
  fi
done
for executable in Nudglet nudglet; do
  if [[ ! -f "$staged_tree/bin/$executable" || ! -x "$staged_tree/bin/$executable" ]]; then
    printf 'The staged prefix is missing bin/%s.\n' "$executable" >&2
    exit 2
  fi
done

mkdir -p -- \
  "$staged_tree/share/applications" \
  "$staged_tree/share/metainfo" \
  "$staged_tree/share/icons/hicolor/scalable/apps"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.desktop" \
  "$staged_tree/share/applications/org.nudglet.Nudglet.desktop"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.metainfo.xml" \
  "$staged_tree/share/metainfo/org.nudglet.Nudglet.metainfo.xml"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.svg" \
  "$staged_tree/share/icons/hicolor/scalable/apps/org.nudglet.Nudglet.svg"

tar -czf "$archive" -C "$temporary_root" flatpak-input
if [[ ! -s "$archive" ]]; then
  printf 'The Flatpak prefix archive was not created.\n' >&2
  exit 1
fi
printf 'Created %s\n' "$archive"
