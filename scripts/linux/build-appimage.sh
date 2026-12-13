#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: build-appimage.sh --prefix DIR --linuxdeploy FILE --appimagetool FILE --output FILE [--arch x86_64|aarch64]

Build an AppImage from an existing CMake install prefix. No dependencies are downloaded.
EOF
}

prefix=''
linuxdeploy=''
appimagetool=''
output=''
architecture=''

while (($# > 0)); do
  case "$1" in
    --prefix|--linuxdeploy|--appimagetool|--output|--arch)
      if (($# < 2)); then
        printf 'Missing value for %s\n' "$1" >&2
        usage >&2
        exit 2
      fi
      option="$1"
      value="$2"
      shift 2
      case "$option" in
        --prefix) prefix="$value" ;;
        --linuxdeploy) linuxdeploy="$value" ;;
        --appimagetool) appimagetool="$value" ;;
        --output) output="$value" ;;
        --arch) architecture="$value" ;;
      esac
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      printf 'Unknown argument: %s\n' "$1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ -z "$prefix" || -z "$linuxdeploy" || -z "$appimagetool" || -z "$output" ]]; then
  usage >&2
  exit 2
fi

case "$(uname -s)" in
  Linux) ;;
  *) printf 'AppImage assembly requires a Linux host.\n' >&2; exit 2 ;;
esac

if [[ -z "$architecture" ]]; then
  architecture="$(uname -m)"
fi
case "$architecture" in
  x86_64|aarch64) ;;
  *) printf 'Unsupported AppImage architecture: %s (expected x86_64 or aarch64).\n' "$architecture" >&2; exit 2 ;;
esac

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

resolve_tool() {
  local requested="$1"
  local resolved=''
  if [[ "$requested" == */* ]]; then
    [[ -f "$requested" && -x "$requested" ]] || return 1
    resolved="$(cd -- "$(dirname -- "$requested")" && printf '%s/%s' "$PWD" "$(basename -- "$requested")")"
  else
    resolved="$(command -v -- "$requested" || true)"
    [[ -n "$resolved" && -x "$resolved" ]] || return 1
  fi
  printf '%s\n' "$resolved"
}

if ! linuxdeploy="$(resolve_tool "$linuxdeploy")"; then
  printf 'linuxdeploy must name an executable file or a command on PATH.\n' >&2
  exit 2
fi
if ! appimagetool="$(resolve_tool "$appimagetool")"; then
  printf 'appimagetool must name an executable file or a command on PATH.\n' >&2
  exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
  printf 'Python 3 is required to create the AppImage directory icon.\n' >&2
  exit 2
fi

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repository_root="$(cd -- "$script_dir/../.." && pwd -P)"
package_assets="$repository_root/packaging/linux"

output_directory="$(dirname -- "$output")"
output_name="$(basename -- "$output")"
if [[ "$output_name" != *.AppImage ]]; then
  printf 'Output filename must end in .AppImage: %s\n' "$output_name" >&2
  exit 2
fi
mkdir -p -- "$output_directory"
output_directory="$(cd -- "$output_directory" && pwd -P)"
final_output="$output_directory/$output_name"
if [[ -e "$final_output" || -L "$final_output" ]]; then
  printf 'Refusing to replace existing output: %s\n' "$final_output" >&2
  exit 2
fi

work_directory="$(mktemp -d "$output_directory/.nudglet-appimage.XXXXXX")"
cleanup() {
  case "$work_directory" in
    "$output_directory"/.nudglet-appimage.*) rm -rf -- "$work_directory" ;;
    *) printf 'Refusing to remove unexpected temporary path: %s\n' "$work_directory" >&2; return 1 ;;
  esac
}
trap cleanup EXIT

appdir="$work_directory/Nudglet.AppDir"
mkdir -p -- "$appdir/usr"
cp -a -- "$prefix/." "$appdir/usr/"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.desktop" "$appdir/org.nudglet.Nudglet.desktop"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.svg" "$appdir/org.nudglet.Nudglet.svg"
mkdir -p -- "$appdir/usr/share/applications" "$appdir/usr/share/icons/hicolor/scalable/apps"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.desktop" "$appdir/usr/share/applications/org.nudglet.Nudglet.desktop"
install -m 0644 -- "$package_assets/org.nudglet.Nudglet.svg" "$appdir/usr/share/icons/hicolor/scalable/apps/org.nudglet.Nudglet.svg"
python3 "$script_dir/create-appimage-diricon.py" "$appdir/.DirIcon"

mapfile -d '' executables < <(find "$appdir/usr/bin" -maxdepth 1 -type f -executable -print0)
if ((${#executables[@]} == 0)); then
  printf 'The install prefix contains no executable programs in bin/.\n' >&2
  exit 2
fi

linuxdeploy_args=(--appdir "$appdir" --desktop-file "$appdir/org.nudglet.Nudglet.desktop" --icon-file "$appdir/org.nudglet.Nudglet.svg")
for executable in "${executables[@]}"; do
  linuxdeploy_args+=(--executable "$executable")
done
APPIMAGE_EXTRACT_AND_RUN=1 ARCH="$architecture" "$linuxdeploy" "${linuxdeploy_args[@]}"

staged_output="$work_directory/$output_name"
APPIMAGE_EXTRACT_AND_RUN=1 ARCH="$architecture" "$appimagetool" "$appdir" "$staged_output"
if [[ ! -f "$staged_output" || ! -s "$staged_output" ]]; then
  printf 'appimagetool did not create a non-empty AppImage at the expected path.\n' >&2
  exit 1
fi
mv -n -- "$staged_output" "$final_output"
if [[ -e "$staged_output" ]]; then
  printf 'Refusing to replace an output created concurrently: %s\n' "$final_output" >&2
  exit 1
fi
printf 'Created %s\n' "$final_output"
