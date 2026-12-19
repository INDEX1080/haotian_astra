#!/system/bin/sh
# service.sh — Launches haotian_astra_d native C switching engine on Xiaomi 15 Pro
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

MODDIR="${0%/*}"
. "$MODDIR/common.sh"

DAEMON="$MODDIR/bin/haotian_astra_d"
PROP_FILE="$MODDIR/module.prop"
BASE_DESC="小米15 Pro (haotian / HyperOS 4) 专属阶梯超频切频引擎与 WebUI（零轮询事件驱动、SF 1035+31117 分档 LTPO、144/165/185Hz 动态阶梯、单应用规则、240/300Hz 触控联动、小米显示调试与底层超频调校联动；需配合超频 KO 或 DTBO）"

mkdir -p "$DATA"
chmod 0755 "$DATA"

# Wait for Android boot completion
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 120 ]; do
  sleep 1
  i=$((i + 1))
done
[ "$(getprop sys.boot_completed)" = "1" ] || exit 1

# Always re-scan live SurfaceFlinger modes on every boot so stale OC mode IDs
# never persist if the OC KO was disabled or auto-skipped on a recovery boot.
sleep 8
i=0
while [ "$i" -lt 20 ]; do
  if scan_rates > "$RATES.tmp" 2>/dev/null && [ -s "$RATES.tmp" ]; then
    mv -f "$RATES.tmp" "$RATES"
    chmod 0644 "$RATES"
    break
  fi
  rm -f "$RATES.tmp"
  sleep 2
  i=$((i + 1))
done

# Ensure settings.conf exists with module-default ltpo_mode if first run
if [ ! -f "$CONF" ]; then
  DEF_LTPO="$(cat "$MODDIR/ltpo_mode" 2>/dev/null | tr -d '\r\n')"
  [ -n "$DEF_LTPO" ] || DEF_LTPO="compat"
  cat > "$CONF.tmp" <<EOF
global_id=
app_switch=1
app_interval=2
home_res=
ltpo_mode=$DEF_LTPO
touch_mode=auto
EOF
  mv -f "$CONF.tmp" "$CONF"
  chmod 0644 "$CONF"
fi

# Stop any previous instance of haotian_astra_d
for p in $(pidof haotian_astra_d 2>/dev/null); do
  kill "$p" 2>/dev/null || true
done
sleep 0.2

if [ -x "$DAEMON" ]; then
  nohup "$DAEMON" "$MODDIR" "$DATA" >/dev/null 2>&1 &
  echo "$!" > "$PIDFILE"
  LTPO_SHOW="$(grep '^ltpo_mode=' "$CONF" 2>/dev/null | cut -d= -f2)"
  [ -n "$LTPO_SHOW" ] || LTPO_SHOW="compat"
  sed -i "s|^description=.*|description=${BASE_DESC} [运行中 · LTPO:${LTPO_SHOW}]|" "$PROP_FILE" 2>/dev/null || true
fi

# Auto-restore SurfaceFlinger native FPS overlay on boot if enabled
if [ -f "$DEBUG_CONF" ]; then
  FPS_BOOT="$(grep -m1 '^fps_overlay_boot=' "$DEBUG_CONF" 2>/dev/null | cut -d= -f2 | tr -d ' \r\n')"
  if [ "$FPS_BOOT" = "1" ]; then
    service call SurfaceFlinger 1034 i32 1 >/dev/null 2>&1 || true
    awk 'BEGIN{f=0} /^fps_overlay=/{print "fps_overlay=1";f=1;next} {print} END{if(!f)print "fps_overlay=1"}' \
      "$DEBUG_CONF" > "${DEBUG_CONF}.tmp" && mv -f "${DEBUG_CONF}.tmp" "$DEBUG_CONF"
  else
    awk 'BEGIN{f=0} /^fps_overlay=/{print "fps_overlay=0";f=1;next} {print} END{if(!f)print "fps_overlay=0"}' \
      "$DEBUG_CONF" > "${DEBUG_CONF}.tmp" && mv -f "${DEBUG_CONF}.tmp" "$DEBUG_CONF"
  fi
fi

exit 0
