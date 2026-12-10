#!/system/bin/sh
# astra.sh — CLI & WebUI helper for haotian_astra
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

MODDIR="${0%/*}"
. "$MODDIR/common.sh"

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
  status)
    PID="$(pidof haotian_astra_d 2>/dev/null)"
    echo "pid=${PID:-stopped}"
    [ -f "$STATE" ] && cat "$STATE"
    if [ -n "$PID" ] && [ -r "/proc/$PID/status" ]; then
      awk '/^voluntary_ctxt_switches:/{print "voluntary_ctxt_switches="$2}' "/proc/$PID/status"
    fi
    ;;
  *)
    echo "Usage: sh $0 {scan|apps|reload|reset|status}"
    exit 1
    ;;
esac
