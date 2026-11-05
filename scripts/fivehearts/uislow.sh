#!/bin/bash
# 容器内自动走查：大厅 → 相册回放 → 故事/章节地图（拖动）→ 剧情视频。
# 用日志标记做同步（wait_for），不靠固定 sleep 猜加载时间。
#
#   SECS=180 bash /work/scripts/fivehearts/uislow.sh
set -u
: "${SECS:=180}"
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
mark() { send "mark $1"; }
tapxy() { send "touch down $1 $2"; sleep 0.25; send "touch up"; }
btn() { send "btn $1 down"; sleep 0.15; send "btn $1 up"; }
wait_for() { # pattern timeout_s
    local pat="$1" tmo="${2:-20}" t0=$SECONDS
    while [ $((SECONDS - t0)) -lt "$tmo" ]; do
        if [ -f "$DIAG" ] && grep -aq "$pat" "$DIAG"; then echo "  ok(${SECONDS}s): $pat"; return 0; fi
        sleep 0.5
    done
    echo "  TIMEOUT(${tmo}s): $pat"; return 1
}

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

mark boot
sleep 14; btn a              # 跳过 INTRO（A 键路径）
wait_for 'LOBBY 播放中' 90; sleep 2; shot 00-lobby

# ---- 相册 → 全屏回放（验证取景 size）----
mark album; tapxy 33 432
wait_for 'StorySelect|Album|SelectDiag' 15 || true
sleep 3; shot 01-album
mark album-pick; tapxy 320 240
wait_for 'AlbumPlay' 20
sleep 2; shot 02-album-play
mark album-ui; btn a; sleep 2; shot 03-album-play-ui
mark album-back; btn b; sleep 3; shot 04-album-back

# ---- 故事 → 章节地图（拖）→ 章节 → 剧情视频 ----
mark story; tapxy 587 387
wait_for 'ChapterMap' 20
sleep 2; shot 05-chapter
mark drag; send "drag 520 300 220 300 20 700"; sleep 2; shot 06-chapter-dragged
mark chapter-pick; tapxy 300 330          # 第 2 章卡片（拖动后仍在视野内）
wait_for 'OnNodePrepared|StoryTrace' 20
sleep 3; shot 07-chapter-open
mark advance; tapxy 320 240; sleep 3; shot 08-after-tap
wait_for 'OnVideoPrepared' 25
sleep 3; shot 09-video
sleep 4; shot 10-video-later
mark video-ui; btn a; sleep 2; shot 11-video-ui

echo "--- AlbumPlay 取景"
grep -a 'AlbumPlay' "$DIAG" | tail -5
echo "--- Story 标记"
grep -a 'OnNodePrepared\|OnVideoPrepared\|ChapterMap\]' "$DIAG" | tail -8
echo "--- UDP"
grep -a 'BD-UDP' "$LOG" | tail -12
wait "$PID"
kill $XVFB 2>/dev/null
