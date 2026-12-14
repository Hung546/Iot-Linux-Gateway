#!/bin/sh
### BEGIN INIT INFO
# Provides:          uit_n06_gateway
# Required-Start:    $network $remote_fs
# Required-Stop:     $network $remote_fs
# Default-Start:     2 3 4 5
# Default-Stop:      0 1 6
# Short-Description: UIT N06 Embedded Linux Gateway + Watchdog
### END INIT INFO

WORKDIR="/home/root"
BIN="${WORKDIR}/UIT_N06_Gateway"
PORT="8080"
LOGFILE="/tmp/gw.log"
PIDFILE="/tmp/uit_n06_gateway.pid"
WATCHDOG_PID="/tmp/uit_n06_gateway_wd.pid"

run_watchdog() {
    cd "$WORKDIR" || exit 1
    while true; do
        echo "[$(date -u '+%Y-%m-%dT%H:%M:%SZ')] [WATCHDOG] Starting UIT_N06_Gateway..." >> "$LOGFILE"
        "$BIN" "$PORT" >> "$LOGFILE" 2>&1 &
        CHILD_PID=$!
        echo "$CHILD_PID" > "$PIDFILE"
        wait "$CHILD_PID"
        EXIT_CODE=$?
        rm -f "$PIDFILE"
        if [ "$EXIT_CODE" -eq 0 ]; then
            echo "[$(date -u '+%Y-%m-%dT%H:%M:%SZ')] [WATCHDOG] Clean exit (code 0)." >> "$LOGFILE"
            break
        fi
        echo "[$(date -u '+%Y-%m-%dT%H:%M:%SZ')] [WATCHDOG] Exited with code $EXIT_CODE. Restarting in 3s..." >> "$LOGFILE"
        sleep 3
    done
}

start() {
    if [ -f "$WATCHDOG_PID" ] && kill -0 "$(cat "$WATCHDOG_PID")" 2>/dev/null; then
        echo "UIT_N06_Gateway is already running (watchdog PID $(cat "$WATCHDOG_PID"))."
        return 0
    fi
    if [ ! -x "$BIN" ]; then
        echo "Error: $BIN not found or not executable."
        return 1
    fi
    nohup "$0" _watchdog >/dev/null 2>&1 &
    echo $! > "$WATCHDOG_PID"
    sleep 1
    echo "UIT_N06_Gateway started (watchdog PID $(cat "$WATCHDOG_PID"))."
}

stop() {
    if [ -f "$WATCHDOG_PID" ]; then
        WD_PID=$(cat "$WATCHDOG_PID")
        kill "$WD_PID" 2>/dev/null
        rm -f "$WATCHDOG_PID"
    fi
    if [ -f "$PIDFILE" ]; then
        GW_PID=$(cat "$PIDFILE")
        kill -TERM "$GW_PID" 2>/dev/null
        sleep 1
        kill -0 "$GW_PID" 2>/dev/null && kill -KILL "$GW_PID" 2>/dev/null
        rm -f "$PIDFILE"
    fi
    pkill -f "UIT_N06_Gateway" 2>/dev/null || true
    echo "UIT_N06_Gateway stopped."
}

status() {
    if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
        echo "UIT_N06_Gateway RUNNING (PID $(cat "$PIDFILE"))."
        return 0
    fi
    echo "UIT_N06_Gateway STOPPED."
    return 1
}

case "$1" in
    _watchdog)
        run_watchdog
        ;;
    start)
        start
        ;;
    stop)
        stop
        ;;
    restart)
        stop
        sleep 1
        start
        ;;
    status)
        status
        ;;
    *)
        echo "Usage: $0 {start|stop|restart|status}"
        exit 1
        ;;
esac
