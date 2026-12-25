#!/bin/bash
# Install + launchd-register the EdgeTTS service on this Mac. Idempotent.
set -e
DIR="$HOME/edge-tts-server"
mkdir -p "$DIR"
cp "$(dirname "$0")/tts_server.py" "$DIR/tts_server.py"
if [ ! -x "$DIR/venv/bin/python" ]; then
  /usr/bin/python3 -m venv "$DIR/venv"
fi
"$DIR/venv/bin/pip" install -q --upgrade edge-tts
PLIST="$HOME/Library/LaunchAgents/com.muse.edge-tts.plist"
mkdir -p "$HOME/Library/LaunchAgents"
cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.muse.edge-tts</string>
  <key>ProgramArguments</key>
  <array>
    <string>$DIR/venv/bin/python</string>
    <string>$DIR/tts_server.py</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardOutPath</key><string>$DIR/tts.log</string>
  <key>StandardErrorPath</key><string>$DIR/tts.log</string>
</dict>
</plist>
EOF
launchctl bootout "gui/$(id -u)/com.muse.edge-tts" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$PLIST"
sleep 2
echo "--- health ---"
curl -s http://127.0.0.1:8765/health; echo
echo "--- synth test ---"
curl -s -o /tmp/tts-test.mp3 "http://127.0.0.1:8765/tts?text=%E4%BD%A0%E5%A5%BD%EF%BC%8C%E6%88%91%E6%98%AF%E8%89%BE%E8%8E%89%E7%B5%B2%E3%80%82"
ls -l /tmp/tts-test.mp3
echo "DONE edge-tts on :8765"
