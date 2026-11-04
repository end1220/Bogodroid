#!/bin/bash
# 逐秒抓帧 + 游戏侧"每 4 秒关一个 UI 节点"（ui_hide_seq.txt）配合使用：
# 找到水印消失的那一帧，前一个 seq 号就是画出水印的节点。
#
#   SECS=80 bash /work/scripts/fivehearts/wmseq.sh
set -u
: "${SECS:=80}"
LOG=/game/log.txt
FRAMES=/game/frames

export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy

rm -rf "$FRAMES"
mkdir -p "$FRAMES"

Xvfb :99 -screen 0 640x480x24 -ac > /game/xvfb.log 2>&1 &
XVFB=$!
for i in $(seq 1 200); do
    [ -e /tmp/.X11-unix/X99 ] || { kill -0 "$XVFB" 2>/dev/null || break; sleep 0.1; continue; }
    xdpyinfo -display :99 >/dev/null 2>&1 && break
    sleep 0.1
done

cd /game || exit 1
cp /boot/unityloader /tmp/bd-unityloader
cp /boot/fivehearts.toml /tmp/bd-fivehearts.toml
chmod +x /tmp/bd-unityloader

timeout -s INT "$SECS" /tmp/bd-unityloader /tmp/bd-fivehearts.toml > "$LOG" 2>&1 &
PID=$!

for t in $(seq 1 "$SECS"); do
    sleep 1
    DISPLAY=:99 import -window root "$FRAMES/f$(printf '%02d' "$t").png" >/dev/null 2>&1
done

wait "$PID"
echo "frames: $(ls "$FRAMES" | wc -l)"
kill $XVFB 2>/dev/null
