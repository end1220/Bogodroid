#!/bin/bash
# 验证三件事：
#   1) 按住方向键时吸附落点稳定（不再被持续按住带偏）
#   2) 章节节点图里能吸到 Node_xxx（节点不是 Selectable）
#   3) 剧情 UI 贴屏幕边界（顶栏/底栏不再贴旧黑边）
#
#   SECS=120 bash /work/scripts/fivehearts/verify3.sh
set -u
: "${SECS:=120}"
: "${UDP_PORT:=9909}"
LOG=/game/log.txt
DIAG=/game/conf/diag_trace.log
OUT=/game/tour
PASS=0; FAIL=0
export SDL_VIDEODRIVER=x11
export LIBGL_ALWAYS_SOFTWARE=1
export DISPLAY=:99
export SDL_AUDIODRIVER=dummy
export BD_INPUT_UDP="$UDP_PORT"

send() { echo "$1" > "/dev/udp/127.0.0.1/$UDP_PORT" 2>/dev/null || true; }
shot() { DISPLAY=:99 import -window root "$OUT/$1.png" >/dev/null 2>&1; echo "  shot $1"; }
tapxy() { send "touch down $1 $2"; sleep 0.25; send "touch up"; }
cnt() { local c; c=$(grep -ac -- "$1" "$DIAG" 2>/dev/null); echo "${c:-0}"; }
ok() { PASS=$((PASS+1)); echo "  PASS $*"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $*"; }
cursor_pos() { grep -a 'PadCursor' "$LOG" 2>/dev/null | tail -1 | sed 's/.*pos=(\([0-9-]*\),\([0-9-]*\)).*/\1 \2/'; }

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
sleep 8

echo "== 1) 按住方向键 → 吸附后光标应停在按钮中心不动"
snap0=$(cnt PadSnap)
send "btn dpright down"; sleep 1.6
pos_a=$(cursor_pos); sleep 1.2; pos_b=$(cursor_pos)
send "btn dpright up"; sleep 0.8; shot 01-snap-hold
snap1=$(cnt PadSnap)
echo "  cursor: 按住中=$pos_a  再等1.2s=$pos_b"
[ "$snap1" -gt "$snap0" ] && ok "吸附触发" || bad "没有吸附"
[ "$pos_a" = "$pos_b" ] && ok "按住期间光标不动 ($pos_a)" || bad "按住期间漂移 ($pos_a → $pos_b)"
grep -a 'PadSnap' "$DIAG" | tail -1 | sed 's/^/  /'

echo "== 2) 章节节点图吸附节点"
tapxy 587 387; sleep 5
tapxy 95 215                                   # 第 1 章
for i in $(seq 1 40); do grep -aq 'OnExploreOpened\|OnNodePrepared' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 3; shot 02-node-map
for d in dpleft dpup dpright dpdown; do
    send "btn $d down"; sleep 0.6; send "btn $d up"; sleep 1
done
shot 03-node-snap
grep -a 'PadSnap' "$DIAG" | tail -1 | sed 's/^/  /'
if grep -aq 'PadSnap.*target=Node_' "$DIAG"; then ok "吸到了剧情节点"; else bad "没吸到节点"; fi

echo "== 3) 剧情视频 UI 贴边"
tapxy 320 240
for i in $(seq 1 60); do grep -aq 'OnVideoPrepared name=1_' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 4; shot 04-video
tapxy 320 240; sleep 2; shot 05-video-ui
tapxy 320 240; sleep 2; shot 06-video-ui2
echo "  (05-video-ui 里 Back/Home 应贴上方、播放控件应贴下方)"

echo
echo "== 结果：PASS=$PASS FAIL=$FAIL"
wait "$PID"
kill $XVFB 2>/dev/null
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
