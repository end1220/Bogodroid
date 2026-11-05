#!/bin/bash
# 剧情节点图（章节内的节点画布）用手柄拖动：按住 A + 推方向键。
# 进法：大厅 → 故事 → 第 2 章卡片 → 节点图；左右各拖一次，比对画面。
# 注：短章节（节点少）可拖范围本来就小，所以断言是"至少一个方向有效"。
set -u
: "${SECS:=110}"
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
rmse() { compare -metric RMSE "$OUT/$1.png" "$OUT/$2.png" null: 2>&1 | sed 's/.*(\(.*\)).*/\1/'; }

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
for i in $(seq 1 120); do grep -aq 'LOBBY 播放中' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 6
tapxy 587 387; sleep 5
tapxy 300 215                                  # 第 2 章卡片
for i in $(seq 1 40); do grep -aq 'OnExploreOpened\|OnNodePrepared' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 3; shot 01-nodemap
snap0=$(cnt PadSnap); drag0=$(cnt PadDrag)

swipe() { # name button
    send "btn a down"; sleep 0.4
    send "btn $2 down"; sleep 1.6; send "btn $2 up"
    sleep 0.3; send "btn a up"; sleep 1.5; shot "$1"
}
echo "== 按住 A + 右：节点图往右拖"
swipe 02-drag-right dpright
echo "== 按住 A + 左：拖回来"
swipe 03-drag-left dpleft

d1=$(rmse 01-nodemap 02-drag-right); d2=$(rmse 02-drag-right 03-drag-left)
big=$(awk "BEGIN{print ($d1 > $d2 ? $d1 : $d2)}")
awk "BEGIN{exit !($big > 0.02)}" && ok "节点图能被拖动 (right=$d1 left=$d2)" \
    || bad "节点图没动 (right=$d1 left=$d2)"
snap1=$(cnt PadSnap); drag1=$(cnt PadDrag)
[ "$drag1" -ge $((drag0+2)) ] && ok "[PadDrag] 两次都命中可拖对象 ($drag0→$drag1)" \
    || bad "[PadDrag] 次数不对 ($drag0→$drag1)"
[ "$snap1" -eq "$snap0" ] && ok "拖动期间无吸附" || bad "拖动中触发了吸附"

echo
echo "== 结果：PASS=$PASS FAIL=$FAIL"
grep -a 'PadDrag\|OnExploreOpened\|OnNodePrepared' "$DIAG" | tail -5
wait "$PID"
kill $XVFB 2>/dev/null
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
