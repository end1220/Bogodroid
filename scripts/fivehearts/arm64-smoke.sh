#!/bin/bash
# The game directory is an isolated output folder. Input stays on loopback.
set -euo pipefail
export BD_INPUT_UDP=9909 SECS=90 DISPLAY=:99
log=/game/log.txt
: > "$log"
: > /game/conf/pad_debug.on
bash /work/scripts/fivehearts/run.sh > /game/launcher.log 2>&1 &
launcher=$!
send() { echo "$1" > /dev/udp/127.0.0.1/9909; }
await_log() {
    local end=$((SECONDS+$2))
    until grep -aFq "$1" "$log" 2>/dev/null; do
        if (( SECONDS >= end )) || ! kill -0 "$launcher" 2>/dev/null; then
            echo "Missing log: $1" >&2
            tail -12 "$log" >&2
            exit 1
        fi
        sleep .5
    done
}
shot() {
    local path="/game/$1.png"
    import -window root "$path"
    convert "$path" -colorspace Gray -format '%[fx:standard_deviation]\n' info: |
        awk -v label="$1" '{ print label, "stddev=" $1; if ($1 > 0.03) visible=1 } END { exit !visible }'
}
await_log 'prepared channel=0 name=INTRO' 45
sleep 2
send 'tap a 1100'
await_log 'LOBBY 播放中' 35
grep -aEq 'INTRO .*A .*跳过|INTRO 手柄按键继续' "$log"
sleep 12
shot lobby
send 'axis leftx 0.74'
send 'axis lefty -0.61'
sleep 1
send 'axis leftx 0'
send 'axis lefty 0'
sleep 1
shot focus
grep -aF '[PadSnap]' "$log" | tail -2
await_log 'target=Button_Settings' 4
send 'tap a 550'
await_log '[UISettings] Show' 10
sleep 3
shot settings
send 'tap b 550'
sleep 4
shot back
grep -aFq 'nativeInjectEvent keycode=97 action=0' "$log"
# Confirm the menu closed using its static upper-left header, outside the cursor.
compare -metric RMSE -extract 140x48+0+0 /game/settings.png /game/back.png null: 2>/game/back-diff.txt || test "$?" -eq 1
awk -F '[()]' '$2+0 > 0.06 { changed=1 } END { exit !changed }' /game/back-diff.txt
wait "$launcher"
cat /game/launcher.log
grep -q 'unityloader exit=124' /game/launcher.log
if grep -aEq '\[BD-SEGV\]|fatal_error|SIGABRT|SIGSEGV' "$log"; then exit 1; fi
echo 'PASS ARM64 FiveHearts'
