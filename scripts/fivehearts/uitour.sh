#!/bin/bash
# 容器内自动巡场：用 UDP 注入触摸/手柄，逐个打开系统界面并截图。
#
#   SECS=140 bash /work/scripts/fivehearts/uitour.sh
#
# 截图落在 /game/tour/NN-name.png；日志里的 [BD-UDP] mark 用来对齐时间线。
# 坐标是 640x480 设备像素（Unity 的 y 从下往上，这里是屏幕像素 y 从上往下）。
set -u
: "${SECS:=140}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
TOUR=/game/tour
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }
shot()  { DISPLAY=:99 import -window root "$TOUR/$1.png" >/dev/null 2>&1; echo "  shot $1"; }
mark()  { send "mark $1"; }
tapxy() { send "touch down $1 $2"; sleep 0.25; send "touch up"; }
btn()   { send "btn $1 down"; sleep 0.15; send "btn $1 up"; sleep 0.5; }

rm -rf "$TOUR"; mkdir -p "$TOUR"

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

mark intro-skip; tapxy 320 240          # 触摸点一下也能跳 INTRO
sleep 10
mark lobby; shot 00-lobby

# ---- 底部一排系统界面（触摸定位，确定性强）----
mark album;    tapxy 33 432;  sleep 4; shot 01-album;    btn b; sleep 2; shot 01b-album-back
mark ranking;  tapxy 82 452;  sleep 4; shot 02-ranking;  btn b; sleep 2; shot 02b-ranking-back
mark achieve;  tapxy 130 447; sleep 4; shot 03-achieve;  btn b; sleep 2; shot 03b-achieve-back
mark special;  tapxy 178 457; sleep 4; shot 04-special;  btn b; sleep 2; shot 04b-special-back
mark settings; tapxy 619 23;  sleep 4; shot 05-settings; btn b; sleep 2; shot 05b-settings-back

# ---- 手柄路径：方向键吸附 + A 打开 + B 返回 ----
mark pad-left;  btn dpleft;  sleep 1; shot 06-pad-left
mark pad-a;     btn a;       sleep 3; shot 07-pad-open
mark pad-b;     btn b;       sleep 2; shot 08-pad-back

# ---- 故事 / 章节地图（要拖）----
mark story;   tapxy 587 387; sleep 5; shot 09-chapter-map
mark drag-l;  send "drag 520 300 220 300 20 700"; sleep 3; shot 10-map-drag-left
mark drag-r;  send "drag 220 300 520 300 20 700"; sleep 3; shot 11-map-drag-back
mark drag-up; send "drag 320 380 320 140 20 700"; sleep 3; shot 12-map-drag-up

wait "$PID"
echo "--- screenshots"; ls "$TOUR"
echo "--- udp timeline"; grep -a "BD-UDP" "$LOG" | tail -30
echo "--- story/chapter log"; grep -a "ChapterMap\|UILobby\|AlbumPlay\|StoryTrace" /game/conf/diag_trace.log | tail -15
kill $XVFB 2>/dev/null
