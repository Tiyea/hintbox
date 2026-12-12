#!/usr/bin/env bash
set -euo pipefail

usage() {
	cat <<'EOF'
Usage: ./install.sh

Build hintbox and install hintbox plus hintbox-focused-pids.

Environment:
  PREFIX   Installation prefix (default: $HOME/.local)
  DESTDIR  Optional staging directory for packaging

Example:
  sudo env PREFIX=/usr/local ./install.sh
EOF
}

case "${1:-}" in
	-h|--help)
		usage
		exit 0
		;;
	"") ;;
	*)
		usage >&2
		exit 2
		;;
esac

if [[ -z "${PREFIX:-}" ]]; then
	if [[ -z "${HOME:-}" ]]; then
		echo "install.sh: set PREFIX or HOME to choose an installation directory" >&2
		exit 1
	fi
	PREFIX="$HOME/.local"
fi

if [[ "$PREFIX" != /* ]]; then
	echo "install.sh: PREFIX must be an absolute path (got: $PREFIX)" >&2
	exit 1
fi

repo_dir=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)

for tool in make cc pkg-config wayland-scanner install python3; do
	if ! command -v "$tool" >/dev/null 2>&1; then
		echo "install.sh: required build/install tool not found: $tool" >&2
		exit 1
	fi
done

if ! pkg-config --exists wayland-client xkbcommon cairo atspi-2 glib-2.0 gobject-2.0 gio-2.0; then
	cat >&2 <<'EOF'
install.sh: required development libraries were not found by pkg-config.
Install the Wayland client, xkbcommon, Cairo, AT-SPI, GLib, and GIO development
packages for your distribution, then run this script again.
EOF
	exit 1
fi

make -C "$repo_dir"

target_dir="${DESTDIR:-}${PREFIX}/bin"
mkdir -p "$target_dir"
install -m 0755 "$repo_dir/hintbox" "$target_dir/hintbox"
install -m 0755 "$repo_dir/hintbox-focused-pids" "$target_dir/hintbox-focused-pids"

printf 'Installed hintbox and hintbox-focused-pids to %s\n' "$target_dir"
if [[ -z "${DESTDIR:-}" && "$PREFIX" == "${HOME:-}/.local" ]]; then
	printf 'Make sure %s is in your PATH.\n' "$target_dir"
fi
