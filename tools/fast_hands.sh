#!/usr/bin/env bash
# fast_hands.sh: switch XRService's tracking cameras between normal (scene + controller frames, 30 a second each)
# and fast hands (no controller frames, 90 a second; controllers don't track). Test helper for the fast-hands branch.
#
#   fast_hands.sh on [45|60|90]  add our two keys to XRServiceSettings.json (default 90) and restart XRService
#                                (SteamVR and games stay up; head tracking pauses ~10-15 s while it starts again)
#   fast_hands.sh off       remove them and restart XRService
#   fast_hands.sh status    what the file says, and what XRService and the tracker are doing
#   fast_hands.sh log       recent camera / controller lines from XRService and the tracker -> ~/fast_hands_log.txt
#   add --no-restart to on/off to only change the file (it takes effect at XRService's next start), or --steamvr
#   to restart all of SteamVR instead (tried 2026-12-07: SteamVR came back, then XRService restarted on top, so the
#   switch took twice as long)
#
# Only captureSessionSettings.trackingCameras.streamingMode and .slamFrameFPSMode are touched; anything else in the
# file is kept. The first `on` saves the file as it was to ~/.config/frame-hand-tracking/XRServiceSettings.before.json.
set -euo pipefail
F="$HOME/.config/openvr/config/cv/xrservice/XRServiceSettings.json"
BACKUP="$HOME/.config/frame-hand-tracking/XRServiceSettings.before.json"
LOGS="$HOME/.local/share/Steam/logs"
cmd="${1:-status}"
restart=1
xrs_only=1
rate=90
for a in "${@:2}"; do
    case "$a" in
        --no-restart) restart=0 ;; --steamvr) xrs_only=0 ;; --xrservice-only) xrs_only=1 ;; 45|60|90) rate="$a" ;;
        *) echo "unknown option $a"; exit 2 ;;
    esac
done
case "$rate" in 45) FPSMODE=2 ;; 60) FPSMODE=3 ;; *) FPSMODE=4 ;; esac

edit() {  # $1 = on | off
    mkdir -p "$(dirname "$BACKUP")"
    [ -f "$F" ] || echo '{}' > "$F"
    [ "$1" = on ] && [ ! -f "$BACKUP" ] && cp "$F" "$BACKUP"
    python3 - "$F" "$1" "$FPSMODE" <<'EOF'
import json, sys
p, mode, fps_mode = sys.argv[1], sys.argv[2], int(sys.argv[3])
d = json.load(open(p))
c = d.setdefault("captureSessionSettings", {})
t = c.setdefault("trackingCameras", {})
if mode == "on":
    t["streamingMode"] = 0      # SLAM only: no controller frames
    t["slamFrameFPSMode"] = fps_mode   # 2 = 45 a second, 3 = 60, 4 = 90
else:
    t.pop("streamingMode", None)
    t.pop("slamFrameFPSMode", None)
    if not t: c.pop("trackingCameras")
    if not c: d.pop("captureSessionSettings")
d.get("xrSessionSettings", {}).pop("streamingMode", None)  # left over from earlier tests; XRService rejects it
json.dump(d, open(p, "w"), indent=4)
print(json.dumps(d, indent=4))
EOF
}

switch() {  # $1 = on | off. XRService may write its settings file when it quits (it keeps its light-flicker estimate
            # there), so the file is edited after it has quit and before it starts again.
    local pid
    pid="$(pidof XRService || true)"
    if [ "$restart" = 0 ]; then
        edit "$1"; echo "File changed; it applies at XRService's next start"; return
    fi
    if [ "$xrs_only" = 1 ]; then
        if [ -z "$pid" ]; then edit "$1"; echo "XRService isn't running; the change applies when SteamVR starts it"; return; fi
        echo "Restarting XRService (head tracking pauses for several seconds; SteamVR and games keep running)..."
        kill "$pid"
        for _ in $(seq 1 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.2; done
        edit "$1"
    else
        echo "Restarting SteamVR..."
        systemctl --user stop steamvr.service || true
        for _ in $(seq 1 100); do pidof XRService >/dev/null || break; sleep 0.2; done
        edit "$1"
        systemctl --user start steamvr.service || { echo "Couldn't start steamvr.service: start SteamVR yourself"; return; }
    fi
    for _ in $(seq 1 60); do
        sleep 1
        local now; now="$(pidof XRService || true)"
        if [ -n "$now" ] && [ "$now" != "$pid" ]; then echo "XRService is back (pid $now)"; sleep 4; status; return; fi
    done
    echo "XRService didn't come back within 60 s: restart SteamVR"
}

latest_log() { ls -t "$LOGS"/XRService-*.log 2>/dev/null | head -1; }

status() {
    echo "== file: $F"
    python3 -c "import json,sys; t=json.load(open(sys.argv[1])).get('captureSessionSettings',{}).get('trackingCameras',{}); print('   fast hands keys:', {k:t[k] for k in ('streamingMode','slamFrameFPSMode') if k in t} or 'none (normal)')" "$F" 2>/dev/null || echo "   (no file)"
    echo "== XRService: pid $(pidof XRService || echo 'not running'), log $(basename "$(latest_log)")"
    grep -hE "streamingMode|streaming mode|camera FPS|Falling back|invalid setting" "$(latest_log)" 2>/dev/null | tail -4 | sed 's/^/   /'
    echo "== tracker:"
    journalctl --user -u fht-trackerd --since "10 min ago" --no-pager 2>/dev/null | grep -E "fast camera mode|dark frames are back|XRService (dis)?connected" | tail -4 | sed 's/^/   /'
}

case "$cmd" in
    on|off) switch "$cmd" ;;
    status) status ;;
    log)
        out="$HOME/fast_hands_log.txt"
        {
            for f in $(ls -t "$LOGS"/XRService-*.log | head -2); do
                echo "===== $f"
                grep -E "streamingMode|streaming mode|camera FPS|camerasToUse|Falling back|Received controller|invalid setting|SLAM.*Hz" "$f" | tail -30
            done
            echo "===== tracker"
            journalctl --user -u fht-trackerd --since "15 min ago" --no-pager | grep -E "fast camera mode|dark frames are back|XRService (dis)?connected"
            echo "===== SteamVR (controllers)"
            grep -E "Controller c[0-9a-f]+: |Driver 'cv' started activation|disconnect" "$LOGS/vrserver.txt" | tail -15
        } > "$out" 2>&1
        echo "saved $out"
        ;;
    *) sed -n '2,10p' "$0"; exit 2 ;;
esac
