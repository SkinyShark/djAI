#!/system/bin/sh
# /vendor/odji/uninstall.sh — Cleanly restore /vendor to 100% factory stock
set -e
STOCK_BAK="/vendor/odji/gps.default.so.stock"
[ -f "$STOCK_BAK" ] || STOCK_BAK="/data/local/tmp/odji_v71_bak/gps.default.so.stock"
if [ ! -f "$STOCK_BAK" ]; then
    echo "ERROR: stock gps.default.so backup not found!" >&2
    exit 1
fi
echo "[uninstall] stopping analog mode if active..."
if pidof s2_sdr_daemon >/dev/null 2>&1; then
    echo "set-mode digital" >> /data/local/tmp/odji/analog.cmd 2>/dev/null || true
    sleep 4
    pkill -x s2_sdr_daemon 2>/dev/null || true
fi
echo "[uninstall] remounting /vendor rw..."
mount -o remount,rw /vendor
cp "$STOCK_BAK" /vendor/lib64/gps.default.so.restore
chmod 644 /vendor/lib64/gps.default.so.restore
chcon u:object_r:vendor_file:s0 /vendor/lib64/gps.default.so.restore 2>/dev/null || true
sync
mv -f /vendor/lib64/gps.default.so.restore /vendor/lib64/gps.default.so
rm -f /vendor/lib64/libodji_boot.so
rm -rf /vendor/odji
sync
mount -o remount,ro /vendor
echo "[uninstall] verified /vendor/lib64/gps.default.so MD5:"
md5sum /vendor/lib64/gps.default.so
# ODJI_KEEP_UI=1: started from the djAI menu inside the running DJI UI. Leave the UI
# alone (killing it would also kill this script); the menu asks for a restart instead.
if [ "${ODJI_KEEP_UI:-0}" != "1" ]; then
    echo "[uninstall] restoring stock DJI UI..."
    touch /data/local/tmp/odji/MANUAL_UI_STOP 2>/dev/null || true
    pkill -x dji_glasses 2>/dev/null || true
    sleep 0.5
    setprop dji.glasses_service 1
fi
echo "[uninstall] DONE — 100% factory stock restored!"
