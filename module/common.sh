#!/system/bin/sh
# common.sh — Xiaomi 15 Pro (haotian / HyperOS 4) helpers for haotian_astra
# Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara

DATA="/data/adb/haotian_astra"
RATES="$DATA/rates.conf"
CONF="$DATA/settings.conf"
APPS="$DATA/apps.conf"
STATE="$DATA/state.conf"
ORIG="$DATA/orig.conf"
REV="$DATA/rev"
LOG="$DATA/run.log"
PIDFILE="$DATA/astra.pid"
DEBUG_CONF="$DATA/debug.conf"
OC_CTL="/data/adb/modules/haotian_display_oc/oc_ctl.sh"
OC_MOD_DIR="/data/adb/modules/haotian_display_oc"

# Scan clean {normal} display modes from HyperOS SurfaceFlinger.
# Filters out HyperOS LTPO sub-modes (ddic_mode=1/2/5 idle/auto/test) and deduplicates by id.
# Output format: id:w:h:fps:type(native|overclock):base(0|1):ord(0|1..N)
scan_rates() {
  local raw
  raw="$(dumpsys SurfaceFlinger 2>/dev/null | awk '
    /^[[:space:]]*\{id=[0-9]+, hwcId=/ && /\{normal\}/ {
      id=""; w=""; h=""; fps=""
      if (match($0, /id=[0-9]+/)) id = substr($0, RSTART+3, RLENGTH-3)
      if (match($0, /resolution=[0-9]+x[0-9]+/)) {
        res = substr($0, RSTART+11, RLENGTH-11)
        split(res, wh, "x")
        w = wh[1]; h = wh[2]
      }
      if (match($0, /vsyncRate=[0-9]+(\.[0-9]+)?/)) {
        f = substr($0, RSTART+10, RLENGTH-10)
        fps = int(f + 0.5)
      }
      if (id != "" && w != "" && h != "" && fps > 0 && !(id in seen)) {
        seen[id] = 1
        printf "%s:%s:%s:%d\n", id, w, h, fps
      }
    }
  ')"

  # Fallback if ROM does not tag {normal}: deduplicate by (w, h, fps) keeping lowest mode id
  if [ -z "$raw" ]; then
    raw="$(dumpsys SurfaceFlinger 2>/dev/null | awk '
      /^[[:space:]]*\{id=[0-9]+, hwcId=/ {
        id=""; w=""; h=""; fps=""
        if (match($0, /id=[0-9]+/)) id = substr($0, RSTART+3, RLENGTH-3)
        if (match($0, /resolution=[0-9]+x[0-9]+/)) {
          res = substr($0, RSTART+11, RLENGTH-11)
          split(res, wh, "x")
          w = wh[1]; h = wh[2]
        }
        if (match($0, /vsyncRate=[0-9]+(\.[0-9]+)?/)) {
          f = substr($0, RSTART+10, RLENGTH-10)
          fps = int(f + 0.5)
        }
        k = w "x" h ":" fps
        if (id != "" && w != "" && h != "" && fps > 0 && !(k in seen)) {
          seen[k] = 1
          printf "%s:%s:%s:%d\n", id, w, h, fps
        }
      }
    ')"
  fi

  [ -z "$raw" ] && return 1

  printf '%s\n' "$raw" | awk -F: '
    {
      id[NR]=$1; w[NR]=$2; h[NR]=$3; fps[NR]=$4+0
      res[NR]=$2 "x" $3
      if (fps[NR] <= 120) {
        if (!(res[NR] in max_nat) || fps[NR] > max_nat[res[NR]]) {
          max_nat[res[NR]] = fps[NR]
          base_id[res[NR]] = id[NR]
        }
      } else {
        oc_n[res[NR]]++
        oc_idx[res[NR], oc_n[res[NR]]] = NR
      }
      n = NR
    }
    END {
      # Sort overclock tiers ascending by fps per resolution to assign ord=1,2,3...
      for (r in oc_n) {
        cnt = oc_n[r]
        for (i = 1; i <= cnt; i++) {
          for (j = i + 1; j <= cnt; j++) {
            a = oc_idx[r, i]; b = oc_idx[r, j]
            if (fps[a] > fps[b]) {
              oc_idx[r, i] = b; oc_idx[r, j] = a
            }
          }
        }
        for (i = 1; i <= cnt; i++) {
          ord_map[oc_idx[r, i]] = i
        }
      }
      for (i = 1; i <= n; i++) {
        if (fps[i] > 120) {
          printf "%s:%s:%s:%d:overclock:0:%d\n", id[i], w[i], h[i], fps[i], ord_map[i]
        } else {
          is_b = (base_id[res[i]] == id[i]) ? 1 : 0
          printf "%s:%s:%s:%d:native:%d:0\n", id[i], w[i], h[i], fps[i], is_b
        }
      }
    }
  '
}

list_apps() {
  pm list packages -3 2>/dev/null | sed 's/^package://; s/\r$//; s/$/ 0/'
  pm list packages -s 2>/dev/null | sed 's/^package://; s/\r$//; s/$/ 1/'
}

restore_orig() {
  [ -f "$ORIG" ] || return 0
  while IFS='=' read -r k v; do
    case "$k" in
      peak)     ns="system"; key="peak_refresh_rate" ;;
      min)      ns="system"; key="min_refresh_rate" ;;
      user)     ns="system"; key="user_refresh_rate" ;;
      smart)    ns="system"; key="is_smart_fps" ;;
      sec_miui) ns="secure"; key="miui_refresh_rate" ;;
      sec_user) ns="secure"; key="user_refresh_rate" ;;
      *)        continue ;;
    esac
    if [ -z "$v" ] || [ "$v" = "null" ]; then
      settings delete "$ns" "$key" >/dev/null 2>&1
    else
      settings put "$ns" "$key" "$v" >/dev/null 2>&1
    fi
  done < "$ORIG"
}

bump_rev() {
  mkdir -p "$DATA"
  date +%s%3N > "$REV.tmp" 2>/dev/null || date +%s > "$REV.tmp"
  mv -f "$REV.tmp" "$REV"
}
