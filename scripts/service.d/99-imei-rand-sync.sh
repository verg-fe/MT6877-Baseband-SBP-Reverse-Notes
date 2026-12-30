#!/system/bin/sh
# 99-imei-rand-sync.sh — Randomize dual-SIM IMEI (LD0B_001) + MEID/pESN (MD1 RAM & AP props) on every boot

for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
  [ -f "$f" ] && exit 0
done

LOG="/data/local/tmp/imei_boot_sync.log"
if [ "${1:-}" != "--worker" ]; then
  "$0" --worker >/dev/null 2>&1 &
  exit 0
fi

exec >"$LOG" 2>&1
export LD_LIBRARY_PATH=/vendor/lib64:/system/lib64

TOOLS="/data/adb/imei_tools"
LD0B="/mnt/vendor/nvdata/md/NVRAM/NVD_IMEI/LD0B_001"
XML="/data/user_de/0/com.android.phone/shared_prefs/com.android.phone_preferences.xml"

echo "=== $(date) 99-imei-rand-sync start ==="

# 1. Wait for boot, MD1 ready, SIM loaded, and sibling LTE lock scripts completed THIS boot
i=0
while [ $i -lt 240 ]; do
  for f in /data/adb/.shield_safe_mode /sdcard/SHIELD_SAFE_MODE /sdcard/RESCUE /data/adb/SHIELD_SAFE_MODE; do
    if [ -f "$f" ]; then
      echo "Safe mode flag $f present, aborting."
      exit 0
    fi
  done

  BOOT_OK=$(getprop sys.boot_completed)
  MD_OK=$(getprop vendor.ril.md_status_from_ccci)
  SIM_OK=$(getprop gsm.sim.state)
  UP_SEC=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  NOW_EPOCH=$(date +%s 2>/dev/null || echo 0)
  BOOT_EPOCH=$((NOW_EPOCH - UP_SEC))

  LTE_MT=$(stat -c %Y /data/local/tmp/lte_only_boot.log 2>/dev/null || echo 0)
  PWR_MT=$(stat -c %Y /data/local/tmp/lte_min_txpwr_boot.log 2>/dev/null || echo 0)

  if [ "$BOOT_OK" = "1" ] && [ "$MD_OK" = "ready" ] && echo "$SIM_OK" | grep -q "LOADED"; then
    if [ "$UP_SEC" -ge 130 ] && [ "$LTE_MT" -ge "$BOOT_EPOCH" ] && [ "$PWR_MT" -ge "$BOOT_EPOCH" ]; then
      if grep -q "LTE-only boot lock done" /data/local/tmp/lte_only_boot.log 2>/dev/null && \
         grep -q "LTE min TX power boot persist done" /data/local/tmp/lte_min_txpwr_boot.log 2>/dev/null; then
        break
      fi
    fi
  fi
  sleep 1
  i=$((i + 1))
done
sleep 2

echo "Gate ready after ${i}s (uptime=${UP_SEC}s sim=${SIM_OK})"

# Avoid colliding with any running probe
j=0
while [ $j -lt 15 ]; do
  pidof _cc6_dhl_probe ccb_ft_probe >/dev/null 2>&1 || break
  sleep 1
  j=$((j + 1))
done

# 2. Randomize baseband IMEI1 & IMEI2 in LD0B_001 via META
OUT=$("$TOOLS/ccb_ft_probe" meta_setimei --imei1 rand --imei2 rand 2>&1)
echo "$OUT" | grep -E "WRITE|NVRAM_WRITE|rx_count|DENIED|status="
IMEI1=$(echo "$OUT" | sed -n 's/.*WRITE rec=1 imei=\([0-9]\{15\}\).*/\1/p' | head -n 1)
IMEI2=$(echo "$OUT" | sed -n 's/.*WRITE rec=2 imei=\([0-9]\{15\}\).*/\1/p' | head -n 1)

if [ -z "$IMEI1" ] || [ -z "$IMEI2" ]; then
  echo "ERROR: failed to parse new IMEI1/IMEI2"
  exit 1
fi
echo "IMEI1=$IMEI1 IMEI2=$IMEI2 LD0B_sha=$(sha256sum "$LD0B" 2>/dev/null)"

sleep 1
"$TOOLS/_cc6_dhl_probe" ping --uid 0x39 --buf 2 --ms 500 >/dev/null 2>&1 || true
sleep 1

# 3. Sync LD0B_001 into MD1 preread RAM cache (sync-nvram if LDI header present, else direct aligned +0x40 write)
SYNC_OK=0
for attempt in 1 2 3; do
  if "$TOOLS/_cc6_dhl_probe" sync-nvram --uid 0x39 --buf 2 --file "$LD0B" --ms 2500 >/data/local/tmp/_imei_sync_tmp.log 2>&1; then
    SYNC_OK=1
    echo "sync-nvram succeeded on attempt $attempt"
    break
  fi
  if grep -q "lacks LDI magic" /data/local/tmp/_imei_sync_tmp.log 2>/dev/null; then
    echo "0x49101f00 header zeroed; syncing 320B LD0B payload directly to 0x49101f40/0x49101fe0"
    H1=$(od -An -v -tx1 -j 64 -N 160 "$LD0B" | tr -d ' \r\n')
    H2=$(od -An -v -tx1 -j 224 -N 160 "$LD0B" | tr -d ' \r\n')
    if [ "${#H1}" -eq 320 ] && [ "${#H2}" -eq 320 ]; then
      "$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x49101f40 --hex "$H1" --ms 1500 >/dev/null 2>&1
      "$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x49101fe0 --hex "$H2" --ms 1500 >/dev/null 2>&1
      RB=$( "$TOOLS/_cc6_dhl_probe" read --uid 0x39 --buf 2 --va 0x49101f40 --len 16 --width 4 --ms 1500 2>&1 | sed -n 's/.*DATA 0000: //p' | awk '{for(k=1;k<=16;k++) printf $k}' )
      EXP=$(echo "$H1" | cut -c1-32)
      if [ "$RB" = "$EXP" ]; then
        SYNC_OK=1
        echo "direct 320B LD0B RAM sync verified ($RB)"
        break
      fi
    fi
  fi
  sleep 1
  "$TOOLS/_cc6_dhl_probe" ping --uid 0x39 --buf 2 --ms 500 >/dev/null 2>&1 || true
  sleep 1
done
rm -f /data/local/tmp/_imei_sync_tmp.log

if [ "$SYNC_OK" -ne 1 ]; then
  echo "ERROR: LD0B RAM sync failed"
  exit 2
fi

# 4. Generate random 14-digit MEID (9900 + 10 random decimal digits) and compute SHA-1 pESN
RBYTES=$(od -An -v -N 10 -tu1 /dev/urandom)
MEID_TAIL=""
for v in $RBYTES; do
  MEID_TAIL="${MEID_TAIL}$((v % 10))"
done
MEID="9900${MEID_TAIL}"
b0="99"
b1="00"
b2=$(echo "$MEID" | cut -c5-6)
b3=$(echo "$MEID" | cut -c7-8)
b4=$(echo "$MEID" | cut -c9-10)
b5=$(echo "$MEID" | cut -c11-12)
b6=$(echo "$MEID" | cut -c13-14)

o0=$(printf '%03o' 0x$b0)
o1=$(printf '%03o' 0x$b1)
o2=$(printf '%03o' 0x$b2)
o3=$(printf '%03o' 0x$b3)
o4=$(printf '%03o' 0x$b4)
o5=$(printf '%03o' 0x$b5)
o6=$(printf '%03o' 0x$b6)
SHA1_HEX=$(printf "\\$o0\\$o1\\$o2\\$o3\\$o4\\$o5\\$o6" | sha1sum | awk '{print $1}')
p1=$(echo "$SHA1_HEX" | cut -c39-40)
p2=$(echo "$SHA1_HEX" | cut -c37-38)
p3=$(echo "$SHA1_HEX" | cut -c35-36)
PESN_LE="${p1}${p2}${p3}80"

# Preserve existing 2-byte InUse prefix at 0x284b8b14 (typically 0300)
HDR4=$("$TOOLS/_cc6_dhl_probe" read --uid 0x39 --buf 2 --va 0x284b8b14 --len 4 --width 4 --ms 1500 2>&1 | sed -n 's/.*DATA 0000: //p' | awk '{print $1 $2}')
case "$HDR4" in
  [0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]) ;;
  *) HDR4="0300" ;;
esac

MEID_BE_8B="${b0}${b1}${b2}${b3}${b4}${b5}${b6}00"
MEID_INUSE_12B="${HDR4}${b0}${b1}${b2}${b3}${b4}${b5}${b6}000000"
MEID_LE_F2_8B="${b6}${b5}${b4}${b3}${b2}${b1}${b0}f2"
echo "MEID=$MEID pESN_LE=$PESN_LE HDR4=$HDR4"

"$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x284b8b3c --hex "$MEID_BE_8B" --ms 1500 >/dev/null 2>&1
"$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x284b8b14 --hex "$MEID_INUSE_12B" --ms 1500 >/dev/null 2>&1
"$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x284b8b30 --hex "$MEID_LE_F2_8B" --ms 1500 >/dev/null 2>&1
"$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x284b8558 --hex "$PESN_LE" --ms 1500 >/dev/null 2>&1
"$TOOLS/_cc6_dhl_probe" write --uid 0x39 --buf 2 --va 0x490624c8 --hex "$MEID_LE_F2_8B" --ms 1500 >/dev/null 2>&1

# 5. Sync AP properties, strip cached Telephony XML keys, restart com.android.phone
for p in ro.vendor.oem.imei ro.vendor.oem.imei1 ro.ril.oem.imei ro.ril.oem.imei1 ro.ril.miui.imei0; do
  /product/bin/resetprop "$p" "$IMEI1"
done
for p in ro.vendor.oem.imei2 ro.vendor.oem.imei22 ro.ril.oem.imei2 ro.ril.miui.imei1; do
  /product/bin/resetprop "$p" "$IMEI2"
done
for p in ro.vendor.oem.meid ro.ril.oem.meid; do
  /product/bin/resetprop "$p" "$MEID"
done

if [ -f "$XML" ]; then
  sed -i -E '/name="(device_id_key|small_device_id_key|key_imei_slot0|key_imei_slot1)"/d' "$XML"
fi

kill $(pidof com.android.phone) 2>/dev/null || true
sleep 4

k=0
while [ $k -lt 45 ]; do
  if pidof com.android.phone >/dev/null 2>&1 && service check iphonesubinfo 2>/dev/null | grep -q "found"; then
    if [ "$(getprop gsm.sim.state)" = "LOADED,LOADED" ] && [ "$(getprop gsm.network.type)" = "LTE,LTE" ]; then
      break
    fi
  fi
  sleep 1
  k=$((k + 1))
done
echo "Phone restarted in ${k}s (sim=$(getprop gsm.sim.state) net=$(getprop gsm.network.type))"
sleep 10

if [ -x /data/adb/service.d/99-cell-shield.sh ]; then
  /data/adb/service.d/99-cell-shield.sh --reapply >/dev/null 2>&1 || true
fi

# 6. Deterministically settle gsm.current.phone-type=1,1 and LTE|LTE_CA
for try in 1 2 3; do
  settings put global preferred_network_mode 9,9
  settings put global preferred_network_mode1 9
  settings put global preferred_network_mode2 9
  cmd phone set-allowed-network-types-for-users -s 0 01001101011100000111 2>&1 | sed 's/^/  [m9-s0] /'
  cmd phone set-allowed-network-types-for-users -s 1 01001101011100000111 2>&1 | sed 's/^/  [m9-s1] /'
  sleep 3
  settings put global preferred_network_mode 11,11
  settings put global preferred_network_mode1 11
  settings put global preferred_network_mode2 11
  cmd phone set-allowed-network-types-for-users -s 0 01000001000000000000 2>&1 | sed 's/^/  [m11-s0] /'
  cmd phone set-allowed-network-types-for-users -s 1 01000001000000000000 2>&1 | sed 's/^/  [m11-s1] /'
  sleep 4
  PT=$(getprop gsm.current.phone-type)
  A0=$(cmd phone get-allowed-network-types-for-users -s 0 2>&1)
  A1=$(cmd phone get-allowed-network-types-for-users -s 1 2>&1)
  echo "try=${try}: pt=${PT} a0=${A0} a1=${A1}"
  if [ "$PT" = "1,1" ] && [ "$A0" = "LTE|LTE_CA" ] && [ "$A1" = "LTE|LTE_CA" ]; then
    break
  fi
  sleep 4
done

k=0
while [ $k -lt 20 ]; do
  if [ "$(getprop gsm.sim.state)" = "LOADED,LOADED" ] && [ "$(getprop gsm.network.type)" = "LTE,LTE" ]; then
    break
  fi
  sleep 1
  k=$((k + 1))
done

echo "FINAL: phone_type=$(getprop gsm.current.phone-type) sim=$(getprop gsm.sim.state) net=$(getprop gsm.network.type) op=$(getprop gsm.sim.operator.numeric)"
echo "ALLOWED: s0=$(cmd phone get-allowed-network-types-for-users -s 0 2>&1) s1=$(cmd phone get-allowed-network-types-for-users -s 1 2>&1)"
echo "=== $(date) 99-imei-rand-sync done ==="
