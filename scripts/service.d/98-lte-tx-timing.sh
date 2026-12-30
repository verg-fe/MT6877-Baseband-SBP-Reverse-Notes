#!/system/bin/sh
# 98-lte-tx-timing.sh: Boot persistence for dynamic MD1 LTE TXDFE CCList + NRT timing rotator.
# Covers Slot 0 (PUSCH/PUCCH/SRS) + Slot 1 (PRACH); default [-0.407, +1.107] us @ 300~500ms,
# recomputing baselines live from unmodified Writebuffer (0x256c11e8) to prevent NRT/cell-reconfig drift.

for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
  [ -e "$f" ] && exit 0
done

DIR="/data/adb/tx_timing"
BIN="$DIR/lte_tx_timingd"
CFG="$DIR/config"
STATE="$DIR/state"
LOG="$DIR/tx_timing.log"
PIDFILE="$DIR/lte_tx_timingd.pid"

[ -x "$BIN" ] || exit 0

if [ ! -f "$CFG" ]; then
  cat > "$CFG" << 'EOF'
ENABLED=1
MODE=random
MIN_HALF_TS=-68
MAX_HALF_TS=25
FIXED_HALF_TS=0
SYNC_SLOT1=1
ROTATE_MIN_MS=300
ROTATE_MAX_MS=500
POLL_MS=800
VERIFY_MS=1200
STATE_SYNC_MS=2000
EOF
  chmod 0644 "$CFG"
fi

(
  echo "=== $(date) 98-lte-tx-timing boot wait start ==="

  i=0
  while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 60 ]; do
    sleep 3
    i=$((i + 1))
  done

  j=0
  while [ ! -c /dev/ccci_raw_dhl ] || [ "$(getprop vendor.ril.md_status_from_ccci)" != "ready" ]; do
    [ "$j" -ge 60 ] && break
    sleep 2
    j=$((j + 1))
  done

  if [ -x /data/adb/service.d/99-lte-only-lock.sh ]; then
    k=0
    while [ "$k" -lt 120 ]; do
      UP_SEC=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
      NOW_EPOCH=$(date +%s 2>/dev/null || echo 0)
      BOOT_EPOCH=$((NOW_EPOCH - UP_SEC))
      LTE_MT=$(stat -c %Y /data/local/tmp/lte_only_boot.log 2>/dev/null || echo 0)
      if [ "$LTE_MT" -ge "$BOOT_EPOCH" ] && grep -q "LTE-only boot lock done" /data/local/tmp/lte_only_boot.log 2>/dev/null; then
        break
      fi
      sleep 2
      k=$((k + 1))
    done
  fi

  # Yield CCB uid=0x39 to 99-imei-rand-sync.sh so boot IMEI/MEID/pESN sync finishes first without contention
  if [ -x /data/adb/service.d/99-imei-rand-sync.sh ]; then
    m=0
    while [ "$m" -lt 240 ]; do
      UP_SEC=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
      NOW_EPOCH=$(date +%s 2>/dev/null || echo 0)
      BOOT_EPOCH=$((NOW_EPOCH - UP_SEC))
      IMEI_MT=$(stat -c %Y /data/local/tmp/imei_boot_sync.log 2>/dev/null || echo 0)
      if [ "$UP_SEC" -ge 150 ] && [ "$IMEI_MT" -ge "$BOOT_EPOCH" ] && \
         grep -q "99-imei-rand-sync done" /data/local/tmp/imei_boot_sync.log 2>/dev/null; then
        if ! pidof _cc6_dhl_probe ccb_ft_probe >/dev/null 2>&1; then
          break
        fi
      fi
      sleep 2
      m=$((m + 1))
    done
    echo "99-imei-rand-sync gate cleared after ${m} polls (uptime=$(cut -d. -f1 /proc/uptime)s)"
  fi

  sleep 3

  for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
    if [ -e "$f" ]; then
      echo "rescue flag $f present, aborting start"
      exit 0
    fi
  done

  if [ -f "$PIDFILE" ]; then
    OLDPID=$(cat "$PIDFILE" 2>/dev/null)
    if [ -n "$OLDPID" ] && [ -d "/proc/$OLDPID" ]; then
      echo "daemon already running pid=$OLDPID"
      exit 0
    fi
  fi

  export LD_LIBRARY_PATH=/vendor/lib64:/system/lib64
  "$BIN" daemon --cfg "$CFG" --state "$STATE" --log "$LOG" --pid "$PIDFILE" </dev/null >/dev/null 2>&1 &
  sleep 2
  NEWPID=$(cat "$PIDFILE" 2>/dev/null)
  echo "=== $(date) 98-lte-tx-timing launched pid=$NEWPID ==="
) </dev/null >"$DIR/boot.log" 2>&1 &
