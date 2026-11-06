#!/bin/bash
# 抓吸附候选的实际坐标：大厅入口按钮 + 章节图节点（缩略图节点 vs 心形节点）
set -u
: "${SECS:=110}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
DIAG=/game/conf/diag_trace.log
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }
tapxy() { send "touch down $1 $2"; sleep 0.25; send "touch up"; }
press() { send "btn $1 down"; sleep 0.5; send "btn $1 up"; sleep 0.8; }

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

sleep 14; send "btn a down"; sleep 0.15; send "btn a up"
for i in $(seq 1 140); do grep -aq 'LOBBY 播放中' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 8
echo "=== 大厅：按左"
press dpleft
echo "=== 大厅：按上"
press dpup
sleep 1
echo "=== 进故事 → 第 1 章"
tapxy 587 387; sleep 5
tapxy 95 215; sleep 6
echo "=== 章节图：按左"
press dpleft
echo "=== 章节图：按右"
press dpright
echo "=== 章节图：按上"
press dpup
sleep 1
echo "--- PadSnapDiag"
grep -a 'PadSnapDiag' "$LOG" | tail -6
echo "--- PadSnap"
grep -a 'PadSnap]' "$DIAG" | tail -6
wait "$PID"
kill $XVFB 2>/dev/null
