#!/bin/bash
# 用 UDP 驱动虚拟光标/按键/触摸，验证手柄相关交互（容器内没有真手柄）。
#
#   SECS=80 bash /work/scripts/fivehearts/udpdrive.sh
#
# 协议（每行一条，发到 127.0.0.1:$BD_INPUT_UDP）：
#   axis leftx 1.0 / axis lefty -1.0 / axis 0 -32768   （名字或 SDL 轴号）
#   btn a down | btn a up | tap a [ms]
#   touch down 320 240 | touch move 400 240 | touch up
#   mark <任意备注>                                     （在日志里打点）
set -u
: "${SECS:=80}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }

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

shot() { DISPLAY=:99 import -window root "/game/shot_$1.png" >/dev/null 2>&1; echo "shot $1"; }

sleep 16; send "mark intro-skip"; send "tap a"
sleep 8;  shot lobby
sleep 2;  send "mark dpad-right"; send "btn dpright down"
sleep 1;  send "btn dpright up"
sleep 1;  send "mark dpad-up";    send "btn dpup down"
sleep 1;  send "btn dpup up"
sleep 1;  send "mark dpad-left";  send "btn dpleft down"
sleep 1;  send "btn dpleft up"
sleep 1;  send "mark dpad-down";  send "btn dpdown down"
sleep 1;  send "btn dpdown up"
sleep 1;  shot after-dpad
sleep 2;  send "mark axis-right"; send "axis leftx 32767"
sleep 1;  send "axis leftx 0"
sleep 1;  send "mark axis-up";    send "axis lefty -32767"
sleep 1;  send "axis lefty 0"
sleep 1;  shot after-axis
sleep 2;  send "mark tap-a"; send "tap a"
sleep 3;  shot after-a
sleep 2;  send "mark touch-drag"
send "touch down 300 300"
sleep 1;  send "touch move 380 300"
sleep 1;  send "touch up"
sleep 3;  shot after-drag

wait "$PID"
echo "--- udp markers"
grep -a "UDP" "$LOG" | tail -20
kill $XVFB 2>/dev/null
