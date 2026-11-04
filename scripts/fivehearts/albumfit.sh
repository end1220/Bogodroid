#!/bin/bash
# 进入相册 → 播一个视频，验证剧情取景（StoryVideoFit）在容器里的实际效果。
set -u
: "${SECS:=70}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }
shot() { DISPLAY=:99 import -window root "/game/shot_$1.png" >/dev/null 2>&1; echo "shot $1"; }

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

sleep 16; send "tap a"            # 跳过 INTRO
sleep 9;  shot 01-lobby
send "mark to-album"; send "btn dpleft down"; sleep 1; send "btn dpleft up"
sleep 1;  shot 02-after-left
send "tap a"                       # 打开相册
sleep 4;  shot 03-album
send "mark pick"; send "tap a"     # 选第一项
sleep 5;  shot 04-play
send "tap a"
sleep 5;  shot 05-play2

wait "$PID"
grep -a "StoryFit\|AlbumPlay\|UDP" "$LOG" | tail -25
kill $XVFB 2>/dev/null
