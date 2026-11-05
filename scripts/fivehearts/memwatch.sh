#!/bin/bash
# 采游戏进程的内存时间线：每 0.5s 读 /proc/<pid>/status + smaps_rollup，
# 并在关键时刻抓一次 smaps 里 RSS 最大的映射。纯 bash+awk，容器里没 python3。
#
#   SECS=120 bash /work/scripts/fivehearts/memwatch.sh
#
# 产物：/game/mem.csv、/game/mem_phases.txt、/game/mem_top_<phase>.txt
set -u
: "${SECS:=120}"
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
phase() { echo "$(date +%s) $1" >> /game/mem_phases.txt; echo "  phase: $1"; }

top_maps() { # pid phase
    awk '
        /^[0-9a-f]+-[0-9a-f]+ /{
            name=""; for (i=6; i<=NF; i++) name=name (i>6?" ":"") $i;
            if (name=="") name="[anon]";
            next
        }
        /^Rss:/{ rows[name]+=$2 }
        END{ for (k in rows) printf "%d\t%s\n", rows[k], k }
    ' "/proc/$1/smaps" 2>/dev/null | sort -rn | head -10 |
        awk -F'\t' '{ printf "%8.1f MB  %s\n", $1/1024, $2 }' > "/game/mem_top_$2.txt"
}

rm -f /game/mem.csv /game/mem_phases.txt /game/mem_top_*.txt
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
TO_PID=$!

# 真正的游戏进程是 timeout 的子进程，采样要采它，不是 timeout 自己
PID=""
for i in $(seq 1 100); do
    PID=$(pgrep -P "$TO_PID" 2>/dev/null | head -1)
    [ -n "$PID" ] && break
    sleep 0.1
done
echo "game pid=$PID (timeout=$TO_PID)"

( echo "t,rss_kb,pss_kb,hwm_kb,threads"
  while [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; do
      rss=$(awk '/^VmRSS:/{print $2}' /proc/$PID/status 2>/dev/null)
      hwm=$(awk '/^VmHWM:/{print $2}' /proc/$PID/status 2>/dev/null)
      thr=$(awk '/^Threads:/{print $2}' /proc/$PID/status 2>/dev/null)
      pss=$(awk '/^Pss:/{print $2}' /proc/$PID/smaps_rollup 2>/dev/null)
      echo "$(date +%s),${rss:-0},${pss:-0},${hwm:-0},${thr:-0}"
      sleep 0.5
  done ) > /game/mem.csv &

sleep 12; phase boot; send "btn a down"; sleep 0.15; send "btn a up"
for i in $(seq 1 120); do grep -aq 'LOBBY 播放中' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 3; phase lobby; top_maps "$PID" lobby

tapxy 587 387; sleep 5; phase chapter-list
tapxy 300 215
for i in $(seq 1 40); do grep -aq 'OnExploreOpened\|OnNodePrepared' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 3; phase node-map; top_maps "$PID" nodemap

tapxy 320 240
for i in $(seq 1 60); do grep -aq 'OnVideoPrepared name=2_' "$DIAG" 2>/dev/null && break; sleep 0.5; done
sleep 5; phase story-video; top_maps "$PID" video
sleep 8
send "btn b down"; sleep 0.15; send "btn b up"
sleep 5; phase back; top_maps "$PID" back

wait "$TO_PID"
kill $XVFB 2>/dev/null
echo "--- 峰值"
awk -F, 'NR>1{ if ($2>m) m=$2; if ($3>p) p=$3; if ($4>h) h=$4; if ($5>t) t=$5 }
         END{ printf "RSS峰值=%.1f MB  VmHWM=%.1f MB  PSS峰值=%.1f MB  线程峰值=%d\n", m/1024, h/1024, p/1024, t }' /game/mem.csv
echo "--- 各阶段（阶段内 RSS/PSS 最大值，线程取阶段末）"
awk -F'[ ,]+' '
    FNR==NR { t[NR]=$1; name[NR]=$2; n=NR; next }
    FNR==1 { next }
    { ts[FNR]=$1; rss[FNR]=$2; pss[FNR]=$3; thr[FNR]=$5; m=FNR }
    END{
        for (i=1;i<=n;i++){
            lo=t[i]; hi=(i<n? t[i+1] : 1e12);
            r=0; p=0; th=0;
            for (j=2;j<=m;j++) if (ts[j]>=lo && ts[j]<hi) { if (rss[j]>r) r=rss[j]; if (pss[j]>p) p=pss[j]; th=thr[j] }
            printf "%-13s RSS %7.1f MB   PSS %7.1f MB   线程 %d\n", name[i], r/1024, p/1024, th
        }
    }' /game/mem_phases.txt /game/mem.csv
echo "--- 关键阶段映射 top"
for p in lobby nodemap video; do
    echo "[$p]"; head -6 "/game/mem_top_$p.txt" 2>/dev/null
done
