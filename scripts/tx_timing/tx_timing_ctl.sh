#!/system/bin/sh
DIR="/data/adb/tx_timing"
BIN="$DIR/lte_tx_timingd"
CFG="$DIR/config"
STATE="$DIR/state"
LOG="$DIR/tx_timing.log"
PIDFILE="$DIR/lte_tx_timingd.pid"
export LD_LIBRARY_PATH=/vendor/lib64:/system/lib64

get_pid() {
  [ -f "$PIDFILE" ] || return 1
  local p
  p=$(cat "$PIDFILE" 2>/dev/null)
  [ -n "$p" ] && [ -d "/proc/$p" ] && echo "$p" && return 0
  return 1
}

set_kv() {
  local k="$1" v="$2"
  [ -f "$CFG" ] || touch "$CFG"
  if grep -q "^${k}=" "$CFG" 2>/dev/null; then
    sed -i "s|^${k}=.*|${k}=${v}|" "$CFG"
  else
    printf '%s=%s\n' "$k" "$v" >> "$CFG"
  fi
}

signal_hup_or_start() {
  local p
  if p=$(get_pid); then
    kill -HUP "$p"
    sleep 0.3
  else
    start_daemon
  fi
}

start_daemon() {
  if p=$(get_pid); then
    echo "already running (pid=$p)"
    return 0
  fi
  "$BIN" daemon --cfg "$CFG" --state "$STATE" --log "$LOG" --pid "$PIDFILE" </dev/null >/dev/null 2>&1 &
  sleep 1
  if p=$(get_pid); then
    echo "started pid=$p"
  else
    echo "failed to start; tail log:"
    tail -n 15 "$LOG" 2>/dev/null
    return 1
  fi
}

stop_daemon() {
  local p
  if p=$(get_pid); then
    kill -TERM "$p"
    local i=0
    while [ "$i" -lt 30 ] && [ -d "/proc/$p" ]; do
      sleep 0.1
      i=$((i + 1))
    done
    if [ -d "/proc/$p" ]; then
      kill -KILL "$p" 2>/dev/null
      rm -f "$PIDFILE"
      "$BIN" restore --cfg "$CFG"
    fi
    echo "stopped (baseline restored)"
  else
    echo "not running"
  fi
}

case "${1:-status}" in
  status)
    if p=$(get_pid); then
      echo "daemon=running pid=$p"
    else
      echo "daemon=stopped"
    fi
    [ -f "$STATE" ] && cat "$STATE"
    echo "--- recent log ---"
    tail -n 8 "$LOG" 2>/dev/null
    ;;
  log)
    tail -n "${2:-30}" "$LOG" 2>/dev/null
    ;;
  start)
    start_daemon
    ;;
  stop)
    stop_daemon
    ;;
  restart)
    stop_daemon
    start_daemon
    ;;
  reload)
    if p=$(get_pid); then kill -HUP "$p"; echo "reloaded pid=$p"; else start_daemon; fi
    ;;
  pause|disable)
    set_kv ENABLED 0
    signal_hup_or_start
    ;;
  resume|enable)
    set_kv ENABLED 1
    signal_hup_or_start
    ;;
  random)
    set_kv ENABLED 1
    set_kv MODE random
    [ -n "$2" ] && set_kv MIN_HALF_TS "$2"
    [ -n "$3" ] && set_kv MAX_HALF_TS "$3"
    [ -n "$4" ] && set_kv ROTATE_MIN_MS "$4"
    [ -n "$5" ] && set_kv ROTATE_MAX_MS "$5"
    signal_hup_or_start
    ;;
  fixed)
    [ -z "$2" ] && { echo "usage: $0 fixed <half_ts>"; exit 1; }
    set_kv ENABLED 1
    set_kv MODE fixed
    set_kv FIXED_HALF_TS "$2"
    signal_hup_or_start
    ;;
  restore)
    if p=$(get_pid); then
      stop_daemon
    else
      "$BIN" restore --cfg "$CFG"
    fi
    ;;
  *)
    echo "Usage: $0 {status|log [N]|start|stop|restart|reload|pause|resume|random [min max rot_min rot_max]|fixed <half_ts>|restore}"
    exit 1
    ;;
esac
