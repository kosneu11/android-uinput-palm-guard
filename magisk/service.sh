#!/system/bin/sh
# Magisk service.sh for Palm Guard (evdev -> /dev/uinput touchscreen palm filter).
# Usage: service.sh [boot | start | stop | reload | status]

MODDIR=${0%/*}
BIN="$MODDIR/palmguard"
CFG="$MODDIR/config"
LOG="$MODDIR/palmguard.log"
PID_FILE="$MODDIR/palmguard.pid"
TOUCH_DEV="${PALMGUARD_DEV:-touchpanel}"
VIRT_DEV="touchpanel_palm"

log_sh() {
    echo "$(date '+%Y-%m-%d %H:%M:%S') [service] $1" >> "$LOG"
}

stop_palmguard() {
    if [ -f "$PID_FILE" ]; then
        OLD=$(tr -d ' \r\n' < "$PID_FILE" 2>/dev/null)
        if [ -n "$OLD" ] && kill -0 "$OLD" 2>/dev/null; then
            kill "$OLD" 2>/dev/null
            w=0
            while kill -0 "$OLD" 2>/dev/null && [ "$w" -lt 15 ]; do
                sleep 0.2
                w=$((w + 1))
            done
            kill -9 "$OLD" 2>/dev/null
        fi
        rm -f "$PID_FILE"
    fi
    for p in $(pidof palmguard 2>/dev/null); do
        kill "$p" 2>/dev/null
    done
}

wait_for_uinput() {
    w=0
    while [ "$w" -lt 25 ]; do
        if grep -q "Name=\"$VIRT_DEV\"" /proc/bus/input/devices 2>/dev/null; then
            return 0
        fi
        sleep 0.2
        w=$((w + 1))
    done
    return 1
}

ACTION="${1:-boot}"

case "$ACTION" in
    stop)
        stop_palmguard
        log_sh "stopped"
        exit 0
        ;;
    reload)
        P=$(tr -d ' \r\n' < "$PID_FILE" 2>/dev/null)
        if [ -n "$P" ] && kill -0 "$P" 2>/dev/null; then
            kill -HUP "$P"
            echo "reloaded pid=$P"
            exit 0
        fi
        echo "not running"
        exit 1
        ;;
    status)
        P=$(tr -d ' \r\n' < "$PID_FILE" 2>/dev/null)
        if [ -n "$P" ] && kill -0 "$P" 2>/dev/null; then
            echo "palmguard: running (pid=$P)"
            exit 0
        fi
        echo "palmguard: stopped"
        exit 1
        ;;
    boot)
        while [ "$(getprop sys.boot_completed)" != "1" ]; do
            sleep 2
        done
        sleep 2
        ;;
    start)
        ;;
    *)
        echo "Usage: $0 {boot|start|stop|reload|status}"
        exit 2
        ;;
esac

if [ ! -f "$CFG" ] && [ -f "$MODDIR/config.example" ]; then
    cp "$MODDIR/config.example" "$CFG"
fi

stop_palmguard

nohup "$BIN" --dev "$TOUCH_DEV" --config "$CFG" --log "$LOG" >/dev/null 2>&1 </dev/null &
PGUARD_PID=$!
echo "$PGUARD_PID" > "$PID_FILE"
log_sh "started palmguard pid=$PGUARD_PID dev=$TOUCH_DEV"

if wait_for_uinput; then
    log_sh "virtual device $VIRT_DEV is ready"
else
    log_sh "ERROR: virtual device $VIRT_DEV did not appear"
fi
