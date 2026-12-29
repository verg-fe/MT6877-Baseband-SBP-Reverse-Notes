#!/system/bin/sh
echo "=== 1. BACKUP SP80/SP81/SP82 BEFORE ANY WRITE ==="
BAK="/data/local/tmp/sp80_bak_backup"
mkdir -p "$BAK"
for f in SP80A999 SP80B999 SP81A130 SP81B130 SP82A000 SP82B000; do
    if [ ! -f "$BAK/$f" ]; then
        cp -p "/mnt/vendor/nvdata/md/NVRAM/NVD_DATA/$f" "$BAK/$f" || exit 1
    fi
done
sha256sum "$BAK"/SP8* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP80* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP81*

echo "=== 2. CHECK READ-ONLY AT+ESBP QUERY VIA /dev/radio/atci2 (logcat -b radio capture) ==="
printf 'AT+ESBP=7,"SBP_LBS_CP_BLACK_NILR"\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP=8,"SBP_POS_MODE_CAPABILITY_SWITCH"\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP=12\r\n' > /dev/radio/atci2
sleep 2
echo "--- Radio logcat ATCI responses ---"
logcat -b radio -d -t 200 | grep -E 'ATCI|ESBP|SBP_' | tail -n 40
