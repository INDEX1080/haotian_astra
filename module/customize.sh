#!/system/bin/sh
# customize.sh — Xiaomi 15 Pro (haotian) installer for haotian_astra
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

SKIPUNZIP=0

ui_print "========================================"
ui_print "  极速高刷 Astra Pro · 小米15 Pro 适配版"
ui_print "  适配署名: GitHub:MoChara"
ui_print "  基于 Astra_MaxRefresh_Pro 6.1 (GPLv3)"
ui_print "========================================"

DEV="$(getprop ro.product.device)"
VDEV="$(getprop ro.product.vendor.device)"
BRAND="$(getprop ro.product.brand)"
MODEL="$(getprop ro.product.model)"

ui_print "- 设备: ${BRAND} ${MODEL} (${DEV:-$VDEV})"

if [ "$DEV" != "haotian" ] && [ "$VDEV" != "haotian" ]; then
  ui_print "! 警告: 当前设备不是小米 15 Pro (haotian)，请确认面板与 HyperOS 接口兼容。"
fi

# Check whether overclock modes (>120Hz) are already exposed via KO or DTBO
OC_FOUND="$(dumpsys SurfaceFlinger 2>/dev/null | grep -E '\{normal\}' | grep -E 'vsyncRate=(13[0-9]|14[0-9]|15[0-9]|16[0-9]|17[0-9]|18[0-9])' | head -n 1)"
if [ -n "$OC_FOUND" ]; then
  ui_print "- 已检测到系统超频刷新率档位 (>120Hz)"
elif [ -d "/data/adb/modules/haotian_display_oc" ] || [ -d "/data/adb/modules_update/haotian_display_oc" ]; then
  ui_print "- 检测到 haotian_display_oc 超频 KO 模块（重启后将共同生效）"
else
  ui_print "! 提示: 尚未检测到 >120Hz 档位，请确保已刷入超频 KO (haotian_display_oc) 或超频 DTBO。"
fi

# Volume key helper (returns 0=vol_up, 1=vol_down, 2=timeout)
wait_vol_key() {
  local timeout="${1:-15}"
  local ev
  ev="$(timeout "$timeout" getevent -lqc 1 2>/dev/null | grep -E 'KEY_VOLUME(UP|DOWN).*DOWN' | head -n 1)"
  case "$ev" in
    *KEY_VOLUMEUP*)   return 0 ;;
    *KEY_VOLUMEDOWN*) return 1 ;;
    *)                return 2 ;;
  esac
}

LTPO_MODE="compat"

# Preserve previous user choice if upgrading
if [ -f "/data/adb/haotian_astra/settings.conf" ]; then
  PREV_LTPO="$(grep '^ltpo_mode=' /data/adb/haotian_astra/settings.conf 2>/dev/null | cut -d= -f2)"
  case "$PREV_LTPO" in
    compat|disable|hb|keep) LTPO_MODE="$PREV_LTPO" ;;
  esac
  ui_print "- 检测到已有配置，将保留用户数据 (/data/adb/haotian_astra)"
fi

ui_print ""
ui_print "- 请选择默认 LTPO 控制模式（后续也可在 WebUI 随时热切换）:"
ui_print "  [音量+] 智能分档 LTPO (compat · 推荐): 原生档位省电, 超频档 31117 锁定"
ui_print "  [音量-] 切换其他模式 (全局禁用 / 仅高频段锁 / 保留系统)"
ui_print "  (12 秒无操作自动采用: ${LTPO_MODE})"

wait_vol_key 12
r=$?
if [ "$r" -eq 0 ]; then
  LTPO_MODE="compat"
elif [ "$r" -eq 1 ]; then
  ui_print ""
  ui_print "  [音量+] 全局锁定禁用 LTPO (disable): 所有档位 31117 锁定不降频"
  ui_print "  [音量-] 仅超频锁定 (hb): <=120Hz 保留 LTPO, 144/165/185Hz 锁定"
  wait_vol_key 12
  r2=$?
  if [ "$r2" -eq 0 ]; then
    LTPO_MODE="disable"
  elif [ "$r2" -eq 1 ]; then
    LTPO_MODE="hb"
  fi
fi

echo "$LTPO_MODE" > "$MODPATH/ltpo_mode"
ui_print "- 已选定默认 LTPO 模式: ${LTPO_MODE}"

# Set permissions
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$MODPATH/bin/haotian_astra_d" 0 0 0755
set_perm "$MODPATH/astra.sh"            0 0 0755
set_perm "$MODPATH/common.sh"           0 0 0755
set_perm "$MODPATH/service.sh"          0 0 0755
set_perm "$MODPATH/post-fs-data.sh"     0 0 0755
set_perm "$MODPATH/uninstall.sh"        0 0 0755

ui_print ""
ui_print "- 安装完成！重启后在 KernelSU / APatch / WebUI 中管理全局档位与应用规则。"
ui_print "========================================"
