#!/system/bin/sh
# astra.sh — CLI & WebUI helper for haotian_astra
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

MODDIR="${0%/*}"
. "$MODDIR/common.sh"

debug_get_val() {
  k="$1"
  def="$2"
  v="$(grep -m1 "^${k}=" "$DEBUG_CONF" 2>/dev/null | cut -d= -f2 | tr -d ' \r\n')"
  [ -n "$v" ] && echo "$v" || echo "$def"
}

debug_set_val() {
  k="$1"
  v="$2"
  mkdir -p "$DATA"
  [ -f "$DEBUG_CONF" ] || : > "$DEBUG_CONF"
  awk -v k="$k" -v v="$v" '
    BEGIN { found=0 }
    $0 ~ ("^" k "=") { print k "=" v; found=1; next }
    { print }
    END { if (!found) print k "=" v }
  ' "$DEBUG_CONF" > "${DEBUG_CONF}.tmp" && mv -f "${DEBUG_CONF}.tmp" "$DEBUG_CONF"
  chmod 0644 "$DEBUG_CONF" 2>/dev/null || true
}

emit_debug_get() {
  FPS_OV="$(debug_get_val fps_overlay 0)"
  [ "$FPS_OV" = "1" ] || FPS_OV=0
  FPS_BOOT="$(debug_get_val fps_overlay_boot 0)"
  [ "$FPS_BOOT" = "1" ] || FPS_BOOT=0
  DIS_VSYNC="$(settings get global hwui.disable_vsync 2>/dev/null | tr -d ' \r\n')"
  HW_VSYNC=1
  if [ "$DIS_VSYNC" = "true" ] || [ "$DIS_VSYNC" = "1" ]; then
    HW_VSYNC=0
  fi

  echo "FPS_OVERLAY=${FPS_OV}"
  echo "FPS_OVERLAY_BOOT=${FPS_BOOT}"
  echo "HW_VSYNC=${HW_VSYNC}"

  if [ -f "$OC_CTL" ] && grep -q 'tuning-get)' "$OC_CTL" 2>/dev/null; then
    OC_DIS=0
    if [ -f "$OC_MOD_DIR/disable" ] || [ -f "$OC_MOD_DIR/state/disabled" ]; then
      OC_DIS=1
    fi
    echo "OC_MOD_DISABLED=${OC_DIS}"
    sh "$OC_CTL" tuning-get
  else
    echo "OC_INSTALLED=0"
    echo "OC_MOD_DISABLED=0"
  fi
}

do_debug_set() {
  key="$1"
  val="$2"
  case "$val" in
    0|1) ;;
    *)
      echo "ERROR: invalid value '$val' (expected 0 or 1)" >&2
      exit 1
      ;;
  esac

  case "$key" in
    fps_overlay)
      service call SurfaceFlinger 1034 i32 "$val" >/dev/null 2>&1 || true
      debug_set_val fps_overlay "$val"
      ;;
    fps_overlay_boot)
      debug_set_val fps_overlay_boot "$val"
      ;;
    hw_vsync)
      if [ "$val" = "1" ]; then
        settings put global hwui.disable_vsync false >/dev/null 2>&1 || true
      else
        settings put global hwui.disable_vsync true >/dev/null 2>&1 || true
      fi
      debug_set_val hw_vsync "$val"
      ;;
    mi_tp_idle_off|porch_scale|transfer_time_scale|recalc_min_dsi_clk|phy_timing_scale)
      if [ -f "$OC_CTL" ] && grep -q 'tuning-set)' "$OC_CTL" 2>/dev/null; then
        sh "$OC_CTL" tuning-set "$key" "$val" >/dev/null || exit 1
      else
        echo "ERROR: haotian_display_oc v1.8.2+ not installed" >&2
        exit 1
      fi
      ;;
    *)
      echo "ERROR: unknown debug key '$key'" >&2
      exit 1
      ;;
  esac

  emit_debug_get
}

case "$1" in
  scan)
    scan_rates
    ;;
  apps)
    list_apps
    ;;
  reload)
    bump_rev
    for p in $(pidof haotian_astra_d 2>/dev/null); do
      kill -USR1 "$p" 2>/dev/null
    done
    ;;
  reset)
    mkdir -p "$DATA"
    rm -f "$CONF" "$RATES" "$APPS" "$STATE"
    scan_rates > "$RATES.tmp" 2>/dev/null && mv -f "$RATES.tmp" "$RATES"
    bump_rev
    for p in $(pidof haotian_astra_d 2>/dev/null); do
      kill -USR1 "$p" 2>/dev/null
    done
    ;;
  debug-get)
    emit_debug_get
    ;;
  debug-set)
    do_debug_set "$2" "$3"
    ;;
  status)
    PID="$(pidof haotian_astra_d 2>/dev/null)"
    echo "pid=${PID:-stopped}"
    [ -f "$STATE" ] && cat "$STATE"
    if [ -n "$PID" ] && [ -r "/proc/$PID/status" ]; then
      awk '/^voluntary_ctxt_switches:/{print "voluntary_ctxt_switches="$2}' "/proc/$PID/status"
    fi
    ;;
  *)
    echo "Usage: sh $0 {scan|apps|reload|reset|debug-get|debug-set <key> <0|1>|status}"
    exit 1
    ;;
esac
