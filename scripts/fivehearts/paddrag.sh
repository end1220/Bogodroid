#!/bin/bash
# 手柄拖动章节地图（按住 A + 推方向键），连做两次，验证：
#   1) 按在可拖对象上会打 [PadDrag]
#   2) 每次拖动画面都变了（RMSE）
#   3) 拖动过程中不再触发 [PadSnap]（吸附会让滚动位置跳）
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
tapxy 587 387; sleep 5; shot 01-map
snap0=$(cnt PadSnap); drag0=$(cnt PadDrag)

swipe() { # name
    send "btn a down"; sleep 0.4
    send "btn dpright down"; sleep 2.0; send "btn dpright up"
    sleep 0.3; send "btn a up"; sleep 1.2; shot "$1"
}
echo "== 第一次拖动"
swipe 02-swipe1
echo "== 第二次拖动"
swipe 03-swipe2

d1=$(rmse 01-map 02-swipe1); d2=$(rmse 02-swipe1 03-swipe2)
awk "BEGIN{exit !($d1 > 0.02)}" && ok "第一次拖动滚动 (RMSE=$d1)" || bad "第一次拖动没滚动 (RMSE=$d1)"
awk "BEGIN{exit !($d2 > 0.02)}" && ok "第二次拖动继续滚动 (RMSE=$d2)" || bad "第二次拖动没滚动 (RMSE=$d2)"
snap1=$(cnt PadSnap); drag1=$(cnt PadDrag)
[ "$drag1" -gt "$drag0" ] && ok "[PadDrag] 记录到可拖对象 ($drag0→$drag1)" || bad "没有 [PadDrag] 日志"
[ "$snap1" -eq "$snap0" ] && ok "拖动期间没有触发吸附 ($snap0→$snap1)" || bad "拖动中仍触发吸附 ($snap0→$snap1)"

echo
echo "== 结果：PASS=$PASS FAIL=$FAIL"
grep -a 'PadDrag\|PadSnap' "$DIAG" | tail -6
grep -a 'PadCursor' "$LOG" | tail -3
wait "$PID"
kill $XVFB 2>/dev/null
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
