#!/bin/bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PLUGIN_SRC="$ROOT/third_party/adobe-flash-linux/npapi/libflashplayer.so"
MMS_SRC="$ROOT/third_party/adobe-flash-linux/mms.cfg"

if [[ ! -f "$PLUGIN_SRC" ]]; then
  echo "Missing $PLUGIN_SRC" >&2
  exit 1
fi

install -d "$HOME/.adobe"
install -m 0644 "$MMS_SRC" "$HOME/.adobe/mms.cfg"

if [[ "${1:-}" != "" ]]; then
  install -d "$1"
  install -m 0755 "$PLUGIN_SRC" "$1/libflashplayer.so"
  echo "Installed Flash plugin to $1/libflashplayer.so"
else
  echo "Installed $HOME/.adobe/mms.cfg"
  echo "Pass the CasparCG binary directory as the first argument to copy libflashplayer.so next to the server."
fi

echo "Flash also needs GTK2 runtime libraries and an X11 display. For headless hosts:"
echo "  Xvfb :99 -screen 0 1920x1080x32 -ac +extension GLX +render -noreset &"
echo "  export DISPLAY=:99"
