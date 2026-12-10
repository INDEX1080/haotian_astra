#!/system/bin/sh
# uninstall.sh — Safe descent, unlock 31117/1035, restore system settings & clean data
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

MODDIR="${0%/*}"
. "$MODDIR/common.sh"

# Stop daemon first
for p in $(pidof haotian_astra_d 2>/dev/null); do
  kill "$p" 2>/dev/null || true
done
sleep 0.2

# Safe hardware descent if panel is currently in OC (>120Hz)
CUR_FPS="$(cat /sys/class/mi_display/disp-DSI-0/dynamic_fps 2>/dev/null | tr -d '\r\n')"
case "$CUR_FPS" in
  ''|*[!0-9]*) CUR_FPS=0 ;;
esac

if [ "$CUR_FPS" -gt 120 ]; then
  if [ "$CUR_FPS" -gt 144 ]; then
    service call SurfaceFlinger 31117 i32 144 >/dev/null 2>&1
    sleep 0.12
  fi
  if [ "$CUR_FPS" -gt 132 ]; then
    service call SurfaceFlinger 31117 i32 132 >/dev/null 2>&1
    sleep 0.25
  fi
  service call SurfaceFlinger 31117 i32 120 >/dev/null 2>&1
  sleep 0.2
fi

# Release HyperOS 31117 lock and SF 1035 debug override
service call SurfaceFlinger 31117 i32 0 >/dev/null 2>&1
service call SurfaceFlinger 1035 i32 -1 >/dev/null 2>&1

# Restore backed-up system refresh settings
restore_orig

# Remove persistent data directory
rm -rf "$DATA"

exit 0
