#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
case "${1:-}" in
  18|27) ios=$1; shift ;;
  *) echo "usage: tools/mac-build.sh 18|27 [--model name] [--link-kernel]" >&2; exit 2 ;;
esac
export PATH="/opt/homebrew/bin:$PATH"
exec python3 tools/build-camera.py --ios "$ios" "$@"
