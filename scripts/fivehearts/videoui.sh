#!/bin/bash
# 只看剧情视频界面的 UI 位置：进视频 → 点开控制层 → 按方向键让吸附把候选位置打出来。
set -u
: "${SECS:=95}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
DIAG=/game/conf/diag_trace.log
OUT=/game/tour
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }
shot() { DISPLAY=:99 import -window root "$OUT/$1.png" >/dev/null 2>&1; echo "  shot $1"; }
tapxy() { send "touch down $1 $2"; sleep 0.25; send "touch up"; }

rm -rf "$OUT"; mkdir -p "$OUT"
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
sleep 6
tapxy 587 387; sleep 5          # 故事
tapxy 95 215; sleep 3           # 第 1 章
tapxy 320 240                   # 播放
for i in $(seq 1 60); do grep -aq 'OnVideoPrepared name=1_' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 4; shot 01-video
tapxy 320 240; sleep 2; shot 02-ui-on
send "btn dpleft down"; sleep 0.5; send "btn dpleft up"; sleep 1
tapxy 320 240; sleep 2; shot 03-toggled
echo "--- PadSnapDiag"
grep -a 'PadSnapDiag' "$LOG" | tail -2
echo "--- PadSnap"
grep -a 'PadSnap]' "$DIAG" | tail -3
wait "$PID"
kill $XVFB 2>/dev/null
