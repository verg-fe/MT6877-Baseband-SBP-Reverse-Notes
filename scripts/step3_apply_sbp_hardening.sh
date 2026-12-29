#!/system/bin/sh
echo "=== 1. APPLY 12 FEATURE + 4 DATA HARDENING SWITCHES VIA /dev/radio/atci2 ==="
send_at() {
    printf '%s\r\n' "$1" > /dev/radio/atci2
    usleep 450000 2>/dev/null || sleep 1
}

# 12 Feature switches -> 0 (RAM SIM0+SIM1 + SP80 NVRAM)
for F in \
    SBP_LBS_OTDOA_INTER_FREQ_MEAS \
    SBP_LBS_LPP_R13_ECID_TDD_RXTX_TIME_DIFF_FEATURE \
    SBP_LBS_RESPONSE_EARLY_FIX \
    SBP_LBS_LPP_ACK_REQUESTED_FOR_UL_MSG \
    SBP_GNSS_CAPABILITY_REPORT_GLONASS \
    SBP_GNSS_CAPABILITY_REPORT_BDS \
    SBP_GNSS_CAPABILITY_REPORT_GALILEO \
    SBP_GNSS_CAPABILITY_REPORT_GPS_DUAL_FREQ \
    SBP_GNSS_MD_TIME_SYNC_WCDMA \
    SBP_GNSS_MD_TIME_SYNC_LTE \
    SBP_GNSS_MD_TIME_SYNC_NR \
    SBP_GNSS_MD_TIME_SYNC_LTE_SIB; do
    send_at "AT+ESBP=5,\"$F\",0,0"
done

# 4 Data switches -> 0 (RAM SIM0+SIM1 + SP81 NVRAM)
for D in \
    SBP_POS_MODE_CAPABILITY_SWITCH \
    SBP_POS_MODE_NR_CAPABILITY_SWITCH \
    SBP_MDT_UI_LOCATION_OFF_STORE_REPORT_MODE \
    SBP_MDT_UI_LOCATION_OFF_GPS_REPORT_MODE; do
    send_at "AT+ESBP=6,\"$D\",0,0"
done

sleep 1
echo "=== 2. FULL READBACK ON BOTH SIM SLOTS (atci2=slot0, atci1=slot1) ==="
printf 'AT+ESBP?\r\n' > /dev/radio/atci2
sleep 1
printf 'AT+ESBP?\r\n' > /dev/radio/atci1
sleep 1

echo "=== 3. SP80 & SP81 NVRAM DISK CHECK ==="
ls -l /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP80* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP81*
sha256sum /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP80* /mnt/vendor/nvdata/md/NVRAM/NVD_DATA/SP81*

echo "=== 4. RADIO LOGCAT ATCI RESPONSES ==="
logcat -b radio -d -t 400 | grep -E 'RIL_ATCI_READER' | tail -n 55

echo "=== 5. LIVE SIGNAL VERIFICATION ==="
dumpsys telephony.registry | grep -E 'Phone Id=|mServiceState=|mActiveDataSubId=' | head -n 10
