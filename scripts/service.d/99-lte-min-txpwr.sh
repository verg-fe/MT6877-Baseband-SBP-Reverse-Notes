#!/system/bin/sh
# 99-lte-min-txpwr.sh: Boot persistence for minimum baseband TX power cap
# Caps 2G/3G/4G max TX power backoff at 255 * 0.125 = 31.875 dB
# (LTE PC3 23.0 dBm - 31.875 dB = -8.875 dBm ceiling via AT+ERFTX=1 & AT+ERFTX=9).
for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
  [ -e "$f" ] && exit 0
done

apply_min_txpwr() {
  TAG="$1"
  for DEV in /dev/radio/atci1 /dev/radio/atci2; do
    if [ -c "$DEV" ]; then
      printf 'AT+ERFTX=1,255,255,255\r\n' > "$DEV"
      sleep 0.3
      printf 'AT+ERFTX=9,255,255,255,255,255,255\r\n' > "$DEV"
      sleep 0.3
    fi
  done
  echo "[$TAG] $(date): applied AT+ERFTX=1,255,255,255 & AT+ERFTX=9,..."
}

(
  i=0
  while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 60 ]; do
    sleep 3
    i=$((i + 1))
  done

  j=0
  while [ ! -c /dev/radio/atci1 ] || [ ! -c /dev/radio/atci2 ] || [ -z "$(pidof mtkfusionrild)" ]; do
    [ "$j" -ge 45 ] && break
    sleep 2
    j=$((j + 1))
  done

  sleep 15
  echo "=== $(date) LTE min TX power boot persist start ==="
  apply_min_txpwr "pass1_early"

  if [ -x /data/adb/service.d/99-lte-only-lock.sh ]; then
    k=0
    while [ "$k" -lt 90 ]; do
      if grep -q "LTE-only boot lock done" /data/local/tmp/lte_only_boot.log 2>/dev/null; then
        break
      fi
      sleep 2
      k=$((k + 1))
    done
    sleep 2
    apply_min_txpwr "pass2_post_erat"
  fi

  if [ -c /dev/radio/atci1 ]; then
    printf 'AT+ERFTX=11\r\n' > /dev/radio/atci1
    sleep 0.4
  fi
  echo "--- recent ATCI radio log ---"
  logcat -b radio -d -t 250 -s AT 2>/dev/null | grep -E 'RIL_ATCI2_READER|RIL_ATCI_READER|ERFTX: 11' | tail -n 20
  echo "=== $(date) LTE min TX power boot persist done ==="
) </dev/null >/data/local/tmp/lte_min_txpwr_boot.log 2>&1 &
