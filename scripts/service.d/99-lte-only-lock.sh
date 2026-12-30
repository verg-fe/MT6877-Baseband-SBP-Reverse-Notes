#!/system/bin/sh
# 99-lte-only-lock.sh: Boot persistence for LTE-only (no 2G/3G/NR) & standard IMS ECFG privacy settings.
# Hardened 2026-12-29: bit12-only mask (00000001000000000000 = LTE only, verified by bit_test.sh),
# AT+E5GOPT=0 added, timeout-wrapped single reader, AT output merged into boot.log.
for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
  [ -e "$f" ] && exit 0
done

(
  i=0
  while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 60 ]; do
    sleep 3
    i=$((i + 1))
  done
  sleep 35

  echo "=== $(date) LTE-only boot lock start ==="
  cmd phone set-allowed-network-types-for-users -s 0 00000001000000000000 2>&1
  cmd phone set-allowed-network-types-for-users -s 1 00000001000000000000 2>&1
  settings put global preferred_network_mode 11,11
  settings put global preferred_network_mode1 11
  settings put global preferred_network_mode2 11
  setprop persist.vendor.radio.prefer.network 11,11
  setprop persist.vendor.radio.5g.mode 0
  sleep 10

  if [ -c /dev/pts/12 ]; then
    killall cat 2>/dev/null; sleep 2
    OUT=/data/local/tmp/lte_only_boot_at.out
    : > "$OUT"
    (timeout 90 cat /dev/pts/12 > "$OUT" 2>/dev/null) &
    RPID=$!
    sleep 3
    printf 'AT\r\n' > /dev/pts/12
    sleep 5
    printf 'AT+E5GOPT=0\r\n' > /dev/pts/12
    sleep 15
    printf 'AT+ERAT=3,0\r\n' > /dev/pts/12
    sleep 20
    printf 'AT+ECFGSET="user_agent","IMS"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ECFGSET="omit_sip_instance_in_contact","1"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ECFGSET="sub_contact_with_sip_instance","0"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ECFGSET="initial_reg_without_pani","1"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ECFGSET="add_country_to_pani","0"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ECFGSET="add_timezone_to_pani","0"\r\n' > /dev/pts/12
    sleep 3
    printf 'AT+ERAT?\r\n' > /dev/pts/12
    sleep 25
    kill "$RPID" 2>/dev/null; wait "$RPID" 2>/dev/null; killall cat 2>/dev/null
    echo "--- AT OUTPUT ---"; cat "$OUT"
  fi

  echo "slot0=$(cmd phone get-allowed-network-types-for-users -s 0 2>&1)"
  echo "slot1=$(cmd phone get-allowed-network-types-for-users -s 1 2>&1)"
  echo "=== $(date) LTE-only boot lock done ==="
) >/data/local/tmp/lte_only_boot.log 2>&1 &
