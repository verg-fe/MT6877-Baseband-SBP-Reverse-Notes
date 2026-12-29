#!/system/bin/sh
echo "=== 0. HEALTH CHECK ==="
uptime
ps -A | grep -E 'com\.android\.phone|mtkfusionrild'
dumpsys telephony.registry | grep -E 'Phone Id=|mServiceState=' | head -n 8

echo "=== 1. FULL BASELINE AT+ESBP? BEFORE WRITE ==="
printf 'AT+ESBP?\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP=7,"SBP_LBS_CP_BLACK_NILR"\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP=7,"SBP_LBS_CP_BLACK_NILR"\r\n' > /dev/radio/atci1
sleep 1

echo "=== 2. SINGLE-BIT WRITE: SBP_LBS_CP_BLACK_NILR = 1 (sim=0 -> RAM+SP80) ==="
printf 'AT+ESBP=5,"SBP_LBS_CP_BLACK_NILR",1,0\r\n' > /dev/radio/atci2
sleep 2

echo "=== 3. READBACK BOTH CHANNELS + FULL AT+ESBP? ==="
printf 'AT+ESBP=7,"SBP_LBS_CP_BLACK_NILR"\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP=7,"SBP_LBS_CP_BLACK_NILR"\r\n' > /dev/radio/atci1
sleep 1
printf 'AT+ESBP?\r\n' > /dev/radio/atci2
sleep 2

echo "=== 4. CHECK SP80 DISK UPDATE ==="
ls -l /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP80* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP81*
sha256sum /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP80* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP81*

echo "=== 5. RADIO LOGCAT CAPTURE ==="
logcat -b radio -d -t 400 | grep -E 'RIL_ATCI_READER|ESBP' | tail -n 50
