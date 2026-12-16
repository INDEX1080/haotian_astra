/*
 * haotian_astra_d — Xiaomi 15 Pro (haotian / HyperOS 4) Native C Switching Engine
 * Adapted from Astra_MaxRefresh_Pro 6.1 (GPLv3) by GitHub:MoChara
 *
 * Key Xiaomi 15 Pro adaptations:
 *   1. Zero-polling kernel-event loop via /dev/mi_display/disp_feature (POWER + FPS)
 *      + Linux inotify on /data/adb/haotian_astra (rev/settings/rates/apps):
 *        - Screen OFF: infinite poll() sleep (0.00% CPU, 0 wakeups/sec)
 *        - Screen ON with no per-app rules (or app_switch=0): infinite poll() sleep
 *        - Screen ON with active per-app rules: checks mFocusedApp every app_interval s
 *   2. Pure Astra takeover mode with Xiaomi 15 Pro hardware-safe stepped ramping:
 *        - Ascending:  base(120) -> 132 -> 144 -> 165 (120/100ms per rung)
 *        - Descending: 165 -> 144 -> 132 (250ms LB settle) -> 120 (200ms 1286M+6d00) -> 60/90
 *        - Cross-res:  always descends safely to 120Hz before switching resolution via SF 1035
 *        - Wake re-apply: ramps cleanly from base(120) up to target OC tier on OFF->ON
 *   3. HyperOS 4 SF 1035 + SF 31117 paired LTPO control (no OPLUS resetprops):
 *        - compat  : Native tiers (<=120Hz) keep HyperOS LTPO (peak capped, 31117=0);
 *                    OC tiers (>120Hz) lock via SF 31117 (prevents 110ms drop, keeps DPU Idle PC)
 *        - disable : All tiers locked via SF 31117 (zero LTPO drop)
 *        - hb      : <=132Hz keep HyperOS LTPO; >132Hz (144/165Hz) lock via SF 31117
 *        - keep    : Releases 31117/1035 and restores original system refresh settings
 *   4. Direct /dev/xiaomi-touch ioctl (mode=1011) touch report-rate linking:
 *        - auto (<=144Hz -> 240Hz, >=165Hz -> 300Hz) | 240 | 300 | stock
 *   5. Clean coexistence handoff if haotian_ltpo_tierd (from haotian_display_oc) is running.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DYN_FPS_PATH       "/sys/class/mi_display/disp-DSI-0/dynamic_fps"
#define HW_VSYNC_PATH      "/sys/class/mi_display/disp-DSI-0/hw_vsync_info"
#define BRIGHTNESS_PATH    "/sys/class/mi_display/disp-DSI-0/brightness_clone"
#define DOZE_BRIGHT_PATH   "/sys/class/mi_display/disp-DSI-0/doze_brightness"
#define MI_DISP_DEV        "/dev/mi_display/disp_feature"
#define XIAOMI_TOUCH_DEV   "/dev/xiaomi-touch"

/* Verified from Xiaomi 15 Pro msm_drm.ko & xiaomi_touch.ko */
#define MI_DISP_IOCTL_REGISTER_EVENT 0x400c4407UL
#define MI_DISP_PRIMARY              0
#define MI_DISP_EVENT_POWER            0U
#define MI_DISP_EVENT_FPS              4U
#define MI_DISP_EVENT_BRIGHTNESS_CLONE 5U
#define MI_DISP_EVENT_FULLSCREEN_AOD   15U

#define XTOUCH_IOCTL_SELECT_ID       0x5403UL
#define XTOUCH_IOCTL_COMMON_DATA     0xc4085400UL
#define XTOUCH_CMD_SET_CUR_VALUE     0U
#define XTOUCH_MODE_REPORT_RATE      1011U

#define MAX_RATES          64
#define MAX_RULES          512
#define MAX_STEPS          32
#define LOG_MAX_LINES      500
#define LOG_KEEP_LINES     300

struct disp_event_req {
    uint32_t flag;
    int32_t  disp_id;
    uint32_t type;
};

struct disp_event_hdr {
    int32_t  disp_id;
    uint32_t type;
    uint32_t length;
};

struct xiaomi_touch_common_data {
    int8_t   touch_id;
    uint8_t  cmd;
    uint16_t mode;
    uint16_t data_len;
    uint16_t pad;
    int32_t  data_buf[256];
};

typedef struct {
    int id;
    int w;
    int h;
    int fps;
    int is_oc;
    int is_base;
    int ord;
} rate_t;

typedef struct {
    char pkg[160];
    int  mode_id;
} rule_t;

typedef struct {
    int  global_id;         /* -1 if unset */
    int  app_switch;        /* 0 or 1 */
    int  app_interval;      /* 1..10 seconds */
    char home_res[32];
    char ltpo_mode[16];     /* compat | disable | hb | keep */
    char touch_mode[16];    /* auto | 240 | 300 | stock */
} conf_t;

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;

static char g_mod_dir[256]  = "/data/adb/modules/haotian_astra";
static char g_data_dir[256] = "/data/adb/haotian_astra";
static char g_rates_path[320];
static char g_conf_path[320];
static char g_apps_path[320];
static char g_state_path[320];
static char g_log_path[320];
static char g_orig_path[320];
static char g_mod_ltpo_path[320];

static rate_t g_rates[MAX_RATES];
static int    g_nrates = 0;
static rule_t g_rules[MAX_RULES];
static int    g_nrules = 0;
static conf_t g_conf;

static int g_fd_dyn_fps    = -1;
static int g_fd_bright     = -1;
static int g_fd_doze       = -1;
static int g_fd_disp       = -1;
static int g_fd_touch      = -1;
static int g_fd_inotify    = -1;

/* Runtime state */
static int  g_cur_id            = -1;   /* Last known applied mode ID */
static int  g_target_id         = -1;   /* Active target mode ID (-1 = system) */
static int  g_lock_fps          = 0;    /* Current SF 31117 lock (0 = unlocked) */
static int  g_cur_touch_hz      = -1;   /* -1 = uninit, 0 = stock, 240/300 */
static int  g_last_peak_set     = -1;   /* Cached peak_refresh_rate written by us */
static int  g_orig_saved        = 0;
static int  g_last_error        = 0;
static int  g_screen_on         = 1;
static int  g_last_power_val    = -1;
static int  g_in_aod_layer      = 0;
static int  g_aod_entry_bright  = -1;
static int64_t g_aod_pending_since_ms = 0;
static int64_t g_aod_delay_ms         = 3000LL;
static int     g_wake_pending_verify  = 0;
static int64_t g_wake_verify_deadline_ms = 0;
static int     g_last_bright          = -1;
static int64_t g_last_dim_chk_ms      = 0;
static int     g_downshift_pending_id = -1;
static int64_t g_downshift_since_ms   = 0;
static int  g_pending_power     = 0;
static int  g_pending_power_val = -1;
static char g_cur_app[160]      = "";
static int64_t g_last_drift_fix_ms = 0;
static int     g_drift_retries     = 0;

#define AOD_NORMAL_DELAY_MS    3000LL
#define AOD_PULSE_DELAY_MS      800LL
#define OC_DOWNSHIFT_DEBOUNCE_MS 3500LL

static void on_sigterm(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_sigusr1(int sig) {
    (void)sig;
    g_reload = 1;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void trim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' '  || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void trim_log_if_needed(void) {
    FILE *fp = fopen(g_log_path, "r");
    if (!fp) return;
    int count = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp)) count++;
    if (count <= LOG_MAX_LINES) {
        fclose(fp);
        return;
    }
    rewind(fp);
    int skip = count - LOG_KEEP_LINES;
    char tmp[340];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_log_path);
    FILE *out = fopen(tmp, "w");
    if (!out) {
        fclose(fp);
        return;
    }
    int idx = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (idx++ >= skip) fputs(line, out);
    }
    fclose(fp);
    fclose(out);
    chmod(tmp, 0644);
    rename(tmp, g_log_path);
}

static void log_msg(const char *msg) {
    FILE *fp = fopen(g_log_path, "a");
    if (!fp) return;
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_now);
    fprintf(fp, "%s %s\n", ts, msg);
    fclose(fp);
    static int writes = 0;
    if (++writes >= 40) {
        writes = 0;
        trim_log_if_needed();
    }
}

static int run_cmd_capture(const char *cmd, char *out, size_t out_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t total = 0;
    if (out && out_sz > 1) {
        while (total < out_sz - 1) {
            size_t n = fread(out + total, 1, out_sz - 1 - total, fp);
            if (n == 0) break;
            total += n;
        }
        out[total] = '\0';
    }
    int st = pclose(fp);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int read_sysfs_int(int *fd_ptr, const char *path) {
    if (*fd_ptr < 0) {
        *fd_ptr = open(path, O_RDONLY | O_CLOEXEC);
        if (*fd_ptr < 0) return -1;
    }
    char buf[32];
    ssize_t n = pread(*fd_ptr, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        close(*fd_ptr);
        *fd_ptr = -1;
        return -1;
    }
    buf[n] = '\0';
    return atoi(buf);
}

static void write_file_atomic(const char *path, const char *content) {
    char tmp[360];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fputs(content, fp);
    fflush(fp);
    fclose(fp);
    chmod(tmp, 0644);
    rename(tmp, path);
}

/* Stop haotian_ltpo_tierd if present so haotian_astra cleanly owns SF 1035/31117 & touch */
static void handoff_from_ltpo_tierd(void) {
    DIR *dir = opendir("/proc");
    if (!dir) return;
    struct dirent *de;
    pid_t self = getpid();
    int stopped = 0;
    while ((de = readdir(dir)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1 || pid == self) continue;
        char cpath[64], comm[64];
        snprintf(cpath, sizeof(cpath), "/proc/%d/comm", (int)pid);
        FILE *fp = fopen(cpath, "r");
        if (!fp) continue;
        if (fgets(comm, sizeof(comm), fp)) {
            trim_ws(comm);
            if (strcmp(comm, "haotian_ltpo_ti") == 0 ||
                strcmp(comm, "haotian_ltpo_tierd") == 0) {
                kill(pid, SIGTERM);
                stopped++;
            }
        }
        fclose(fp);
    }
    closedir(dir);
    if (stopped > 0) {
        log_msg("检测到 haotian_ltpo_tierd，已接管 SurfaceFlinger 1035/31117 与触控联动控制权");
    }
}

/* ---------------- SurfaceFlinger & Settings Helpers ---------------- */

static int sf_call_1035(int mode_id) {
    char cmd[128], buf[64];
    snprintf(cmd, sizeof(cmd),
             "/system/bin/service call SurfaceFlinger 1035 i32 %d >/dev/null 2>&1",
             mode_id);
    return run_cmd_capture(cmd, buf, sizeof(buf));
}

static int sf_call_31117(int lock_fps) {
    char cmd[128], buf[64];
    snprintf(cmd, sizeof(cmd),
             "/system/bin/service call SurfaceFlinger 31117 i32 %d >/dev/null 2>&1",
             lock_fps);
    int rc = run_cmd_capture(cmd, buf, sizeof(buf));
    if (rc == 0) g_lock_fps = lock_fps;
    return rc;
}

/* Single-shell combined 31117 + 1004/1005 kick (~25ms total instead of ~55ms across 3 forks)
 * so dark-NOLP pre-climb finishes 120->132->144 before desktop renders or backlight ramps. */
static int sf_call_31117_kick(int lock_fps) {
    char cmd[220], buf[64];
    snprintf(cmd, sizeof(cmd),
             "/system/bin/service call SurfaceFlinger 31117 i32 %d >/dev/null 2>&1 && "
             "/system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1; "
             "/system/bin/service call SurfaceFlinger 1005 >/dev/null 2>&1",
             lock_fps);
    int rc = run_cmd_capture(cmd, buf, sizeof(buf));
    if (rc == 0) g_lock_fps = lock_fps;
    return rc;
}

/* Kick SurfaceFlinger to repaint & commit a frame so msm_drm dsi_display_pre_kickoff
 * flushes dyn_bit_clk_pending (PLL + PHY timing) even on a 100% static reading screen. */
static void sf_kick_frame(void) {
    char buf[32];
    run_cmd_capture("/system/bin/service call SurfaceFlinger 1004 >/dev/null 2>&1; "
                    "/system/bin/service call SurfaceFlinger 1005 >/dev/null 2>&1",
                    buf, sizeof(buf));
}

/* Read actual panel TE/VSync frequency from /sys/class/mi_display/disp-DSI-0/hw_vsync_info */
static double read_hw_vsync_fps(void) {
    FILE *fp = fopen(HW_VSYNC_PATH, "r");
    if (!fp) return -1.0;
    char buf[160];
    double fps = -1.0;
    if (fgets(buf, sizeof(buf), fp)) {
        const char *p = strstr(buf, "fps:");
        if (p) {
            fps = strtod(p + 4, NULL);
        }
    }
    fclose(fp);
    return (fps > 1.0 && fps < 400.0) ? fps : -1.0;
}

/* Flush dyn_bit_clk_pending + allow DPU Idle PC to cycle dsi_phy_hw_v7_2_enable():
 * 1. Kick 1 SF frame so dsi_display_pre_kickoff updates link clock & PHY timings.
 * 2. Sleep quietly for quiet_ms (>=180ms on HB->LB boundary) WITHOUT kicking frames,
 *    so DPU enters Idle PC and triggers phy_enable (resyncing SM8750 1.5Gbps analog regs).
 * 3. Kick 1 final SF frame so the newly-enabled PHY clocks frames cleanly at target_fps. */
static double wait_hw_fps_settle(int target_fps, int quiet_ms, int post_ms) {
    (void)target_fps;
    sf_kick_frame();
    if (quiet_ms > 0) {
        usleep((useconds_t)quiet_ms * 1000U);
    }
    sf_kick_frame();
    if (post_ms > 0) {
        usleep((useconds_t)post_ms * 1000U);
    }
    return read_hw_vsync_fps();
}

static void sf_read_active_mode(int *out_id, int *out_w, int *out_h, int *out_fps) {
    if (out_id)  *out_id  = -1;
    if (out_w)   *out_w   = 0;
    if (out_h)   *out_h   = 0;
    if (out_fps) *out_fps = 0;

    FILE *fp = popen("/system/bin/dumpsys SurfaceFlinger 2>/dev/null", "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        const char *am = strstr(line, "activeMode={");
        if (!am) continue;
        int id = -1, w = 0, h = 0;
        double fps = 0.0;
        const char *p = strstr(am, "id=");
        if (p) id = atoi(p + 3);
        p = strstr(am, "resolution=");
        if (p) sscanf(p + 11, "%dx%d", &w, &h);
        p = strstr(am, "vsyncRate=");
        if (p) fps = strtod(p + 10, NULL);
        if (id >= 0) {
            if (out_id)  *out_id  = id;
            if (out_w)   *out_w   = w;
            if (out_h)   *out_h   = h;
            if (out_fps) *out_fps = (int)(fps + 0.5);
            break;
        }
    }
    pclose(fp);
}

static void read_setting_ns(const char *ns, const char *key, char *out, size_t sz) {
    char cmd[160];
    snprintf(cmd, sizeof(cmd), "/system/bin/settings get %s %s 2>/dev/null", ns, key);
    if (run_cmd_capture(cmd, out, sz) != 0) {
        out[0] = '\0';
        return;
    }
    trim_ws(out);
}

static void put_setting_ns(const char *ns, const char *key, const char *val) {
    char cmd[192], buf[32];
    if (!val || val[0] == '\0' || strcmp(val, "null") == 0) {
        snprintf(cmd, sizeof(cmd), "/system/bin/settings delete %s %s >/dev/null 2>&1", ns, key);
    } else {
        snprintf(cmd, sizeof(cmd), "/system/bin/settings put %s %s %s >/dev/null 2>&1", ns, key, val);
    }
    run_cmd_capture(cmd, buf, sizeof(buf));
}

static void ensure_orig_saved(void) {
    struct stat st;
    if (stat(g_orig_path, &st) == 0 && st.st_size > 0) {
        /* Upgrade old orig.conf if missing secure keys */
        FILE *fp = fopen(g_orig_path, "r");
        int has_sec = 0;
        if (fp) {
            char line[128];
            while (fgets(line, sizeof(line), fp)) {
                if (strncmp(line, "sec_miui=", 9) == 0) { has_sec = 1; break; }
            }
            fclose(fp);
        }
        if (has_sec) {
            g_orig_saved = 1;
            return;
        }
    }
    char peak[64], minr[64], user[64], smart[64], smiui[64], suser[64];
    read_setting_ns("system", "peak_refresh_rate", peak, sizeof(peak));
    read_setting_ns("system", "min_refresh_rate", minr, sizeof(minr));
    read_setting_ns("system", "user_refresh_rate", user, sizeof(user));
    read_setting_ns("system", "is_smart_fps", smart, sizeof(smart));
    read_setting_ns("secure", "miui_refresh_rate", smiui, sizeof(smiui));
    read_setting_ns("secure", "user_refresh_rate", suser, sizeof(suser));

    char buf[512];
    snprintf(buf, sizeof(buf),
             "peak=%s\nmin=%s\nuser=%s\nsmart=%s\nsec_miui=%s\nsec_user=%s\n",
             peak, minr, user, smart, smiui, suser);
    write_file_atomic(g_orig_path, buf);
    g_orig_saved = 1;
}

static void restore_orig_settings(void) {
    FILE *fp = fopen(g_orig_path, "r");
    if (!fp) return;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        trim_ws(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;
        if (strcmp(k, "peak") == 0) put_setting_ns("system", "peak_refresh_rate", v);
        else if (strcmp(k, "min") == 0) put_setting_ns("system", "min_refresh_rate", v);
        else if (strcmp(k, "user") == 0) put_setting_ns("system", "user_refresh_rate", v);
        else if (strcmp(k, "smart") == 0) put_setting_ns("system", "is_smart_fps", v);
        else if (strcmp(k, "sec_miui") == 0) put_setting_ns("secure", "miui_refresh_rate", v);
        else if (strcmp(k, "sec_user") == 0) put_setting_ns("secure", "user_refresh_rate", v);
    }
    fclose(fp);
    g_last_peak_set = -1;
}

/* Keep BOTH system and HyperOS secure refresh keys <=120Hz (or 132Hz only for hb native-132).
 * HyperOS 4 DisplayModeDirector reads secure/miui_refresh_rate & secure/user_refresh_rate!
 * SF 31117 overrides DisplayManagerPolicy directly for 132/144/165Hz, so keeping these
 * settings <=120Hz guarantees MiSurfaceFlingerImpl::mUnsetFps NEVER snaps back to 144/165Hz. */
static void set_system_peak_bounds(int peak_fps) {
    if (peak_fps > 132) peak_fps = 120;
    if (peak_fps < 60)  peak_fps = 60;
    if (peak_fps == g_last_peak_set) return;
    ensure_orig_saved();
    char valf[32], vali[32];
    snprintf(valf, sizeof(valf), "%d.0", peak_fps);
    snprintf(vali, sizeof(vali), "%d", peak_fps);
    put_setting_ns("system", "peak_refresh_rate", valf);
    put_setting_ns("system", "min_refresh_rate", "10.0");
    put_setting_ns("system", "user_refresh_rate", vali);
    put_setting_ns("system", "is_smart_fps", "0");
    put_setting_ns("secure", "miui_refresh_rate", vali);
    put_setting_ns("secure", "user_refresh_rate", vali);
    g_last_peak_set = peak_fps;
}

/* ---------------- Direct Xiaomi Touch Report Rate Control ---------------- */

static int touch_set_report_rate(int rate_hz) {
    if (rate_hz <= 0) return 0;
    if (g_fd_touch < 0) {
        g_fd_touch = open(XIAOMI_TOUCH_DEV, O_RDWR | O_CLOEXEC);
        if (g_fd_touch < 0) return -1;
        if (ioctl(g_fd_touch, XTOUCH_IOCTL_SELECT_ID, (unsigned long)0) != 0) {
            close(g_fd_touch);
            g_fd_touch = -1;
            return -1;
        }
    }
    struct xiaomi_touch_common_data d;
    memset(&d, 0, sizeof(d));
    d.touch_id = 0;
    d.cmd = XTOUCH_CMD_SET_CUR_VALUE;
    d.mode = XTOUCH_MODE_REPORT_RATE;
    d.data_len = 1;
    d.data_buf[0] = rate_hz;
    if (ioctl(g_fd_touch, XTOUCH_IOCTL_COMMON_DATA, &d) != 0) {
        close(g_fd_touch);
        g_fd_touch = -1;
        return -1;
    }
    return 0;
}

static void sync_touch_rate(int display_fps, int force_apply) {
    int want_rate = 0;
    if (strcmp(g_conf.touch_mode, "stock") == 0) {
        want_rate = 0;
    } else if (strcmp(g_conf.touch_mode, "240") == 0) {
        want_rate = 240;
    } else if (strcmp(g_conf.touch_mode, "300") == 0) {
        want_rate = 300;
    } else {
        /* auto: <=144Hz -> 240Hz, >=165Hz -> 300Hz */
        want_rate = (display_fps >= 165) ? 300 : 240;
    }

    if (want_rate == 0) {
        g_cur_touch_hz = 0;
        return;
    }
    if (force_apply || want_rate != g_cur_touch_hz) {
        if (touch_set_report_rate(want_rate) == 0) {
            g_cur_touch_hz = want_rate;
        }
    }
}

/* ---------------- Kernel Display Event Interface ---------------- */

static int open_mi_disp_events(void) {
    int fd = open(MI_DISP_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;

    struct disp_event_req req;
    req.flag = 0;
    req.disp_id = MI_DISP_PRIMARY;
    req.type = MI_DISP_EVENT_POWER;
    if (ioctl(fd, MI_DISP_IOCTL_REGISTER_EVENT, &req) != 0) {
        close(fd);
        return -1;
    }
    req.type = MI_DISP_EVENT_FPS;
    (void)ioctl(fd, MI_DISP_IOCTL_REGISTER_EVENT, &req);
    req.type = MI_DISP_EVENT_BRIGHTNESS_CLONE;
    (void)ioctl(fd, MI_DISP_IOCTL_REGISTER_EVENT, &req);
    req.type = MI_DISP_EVENT_FULLSCREEN_AOD;
    (void)ioctl(fd, MI_DISP_IOCTL_REGISTER_EVENT, &req);
    return fd;
}

static void drain_disp_events(int *out_fps, int *out_power, int *out_power_val,
                              int *out_bright, int *out_aod) {
    if (out_fps)       *out_fps = -1;
    if (out_power)     *out_power = 0;
    if (out_power_val) *out_power_val = -1;
    if (out_bright)    *out_bright = -1;
    if (out_aod)       *out_aod = -1;
    if (out_power && g_pending_power) {
        *out_power = 1;
        if (out_power_val) *out_power_val = g_pending_power_val;
        g_pending_power = 0;
        g_pending_power_val = -1;
    }
    if (g_fd_disp < 0) return;

    uint8_t buf[256];
    for (;;) {
        ssize_t n = read(g_fd_disp, buf, sizeof(buf));
        if (n < (ssize_t)sizeof(struct disp_event_hdr)) break;
        struct disp_event_hdr hdr;
        memcpy(&hdr, buf, sizeof(hdr));
        if (hdr.disp_id != MI_DISP_PRIMARY) continue;
        if (hdr.type == MI_DISP_EVENT_FPS && n >= (ssize_t)(sizeof(hdr) + 4)) {
            uint32_t fps = 0;
            memcpy(&fps, buf + sizeof(hdr), 4);
            if (out_fps && fps > 0 && fps <= 500) *out_fps = (int)fps;
        } else if (hdr.type == MI_DISP_EVENT_POWER) {
            int pv = -1;
            if (n >= (ssize_t)(sizeof(hdr) + 4)) {
                uint32_t raw = 0;
                memcpy(&raw, buf + sizeof(hdr), 4);
                pv = (int)raw;
            }
            if (out_power) {
                *out_power = 1;
                if (out_power_val) *out_power_val = pv;
            } else {
                /* Never swallow MI_DISP_EVENT_POWER during internal drain calls! */
                g_pending_power = 1;
                g_pending_power_val = pv;
            }
        } else if (hdr.type == MI_DISP_EVENT_BRIGHTNESS_CLONE &&
                   n >= (ssize_t)(sizeof(hdr) + 4)) {
            int32_t bl = -1;
            memcpy(&bl, buf + sizeof(hdr), 4);
            if (out_bright && bl >= 0) *out_bright = (int)bl;
        } else if (hdr.type == MI_DISP_EVENT_FULLSCREEN_AOD &&
                   n >= (ssize_t)(sizeof(hdr) + 4)) {
            int32_t aod = -1;
            memcpy(&aod, buf + sizeof(hdr), 4);
            if (out_aod && (aod == 0 || aod == 1)) *out_aod = (int)aod;
        }
    }
}

/* Xiaomi 15 Pro msm_drm power_mode: 0=On, 1=Doze(AOD), 2=Doze_Suspend, 3..5=Standby/Suspend/Off.
 * Cross-checked with doze_brightness and brightness_clone so Fullscreen AOD is accurately detected. */
static int is_screen_awake(int ev_power_val) {
    if (ev_power_val > 0) return 0;
    int doze = read_sysfs_int(&g_fd_doze, DOZE_BRIGHT_PATH);
    if (doze > 0) return 0;
    int bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
    if (bright == 0) return 0;
    return 1;
}

/* ---------------- Config & Rate Table Loading ---------------- */

static const rate_t *find_rate_by_id(int id) {
    if (id < 0) return NULL;
    for (int i = 0; i < g_nrates; i++) {
        if (g_rates[i].id == id) return &g_rates[i];
    }
    return NULL;
}

static const rate_t *find_base_for_res(int w, int h) {
    const rate_t *f120 = NULL;
    const rate_t *highest = NULL;
    for (int i = 0; i < g_nrates; i++) {
        if (g_rates[i].w != w || g_rates[i].h != h || g_rates[i].is_oc) continue;
        if (g_rates[i].is_base) return &g_rates[i];
        if (g_rates[i].fps == 120) f120 = &g_rates[i];
        if (!highest || g_rates[i].fps > highest->fps) highest = &g_rates[i];
    }
    return f120 ? f120 : highest;
}

static const rate_t *find_rate_res_fps(int w, int h, int fps) {
    for (int i = 0; i < g_nrates; i++) {
        if (g_rates[i].w == w && g_rates[i].h == h && g_rates[i].fps == fps) {
            return &g_rates[i];
        }
    }
    return NULL;
}

static int find_rule_mode(const char *pkg) {
    if (!pkg || !pkg[0]) return -1;
    for (int i = 0; i < g_nrules; i++) {
        if (strcmp(g_rules[i].pkg, pkg) == 0) return g_rules[i].mode_id;
    }
    return -1;
}

static void load_rates(void) {
    g_nrates = 0;
    FILE *fp = fopen(g_rates_path, "r");
    if (!fp) {
        /* Auto-scan on first boot or after reset */
        char cmd[512], buf[64];
        snprintf(cmd, sizeof(cmd),
                 "/system/bin/sh \"%s/astra.sh\" scan > \"%s.tmp\" 2>/dev/null && mv -f \"%s.tmp\" \"%s\"",
                 g_mod_dir, g_rates_path, g_rates_path, g_rates_path);
        run_cmd_capture(cmd, buf, sizeof(buf));
        fp = fopen(g_rates_path, "r");
        if (!fp) return;
    }
    char line[256];
    while (fgets(line, sizeof(line), fp) && g_nrates < MAX_RATES) {
        trim_ws(line);
        if (!line[0] || line[0] == '#') continue;
        int id = -1, w = 0, h = 0, fps = 0, base = 0, ord = 0;
        char type[32] = "";
        if (sscanf(line, "%d:%d:%d:%d:%31[^:]:%d:%d",
                   &id, &w, &h, &fps, type, &base, &ord) >= 6) {
            rate_t *r = &g_rates[g_nrates++];
            r->id = id;
            r->w = w;
            r->h = h;
            r->fps = fps;
            r->is_oc = (strcmp(type, "overclock") == 0) ? 1 : 0;
            r->is_base = (base == 1) ? 1 : 0;
            r->ord = ord;
        }
    }
    fclose(fp);
}

static void load_default_mod_ltpo(char *out, size_t sz) {
    strncpy(out, "compat", sz - 1);
    out[sz - 1] = '\0';
    FILE *fp = fopen(g_mod_ltpo_path, "r");
    if (!fp) return;
    char buf[32];
    if (fgets(buf, sizeof(buf), fp)) {
        trim_ws(buf);
        if (strcmp(buf, "compat") == 0 || strcmp(buf, "disable") == 0 ||
            strcmp(buf, "hb") == 0 || strcmp(buf, "keep") == 0) {
            strncpy(out, buf, sz - 1);
            out[sz - 1] = '\0';
        }
    }
    fclose(fp);
}

static void load_settings(void) {
    g_conf.global_id = -1;
    g_conf.app_switch = 1;
    g_conf.app_interval = 2;
    g_conf.home_res[0] = '\0';
    load_default_mod_ltpo(g_conf.ltpo_mode, sizeof(g_conf.ltpo_mode));
    strncpy(g_conf.touch_mode, "auto", sizeof(g_conf.touch_mode) - 1);

    FILE *fp = fopen(g_conf_path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        trim_ws(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        trim_ws(k);
        trim_ws(v);
        if (strcmp(k, "global_id") == 0) {
            if (v[0] && isdigit((unsigned char)v[0])) g_conf.global_id = atoi(v);
        } else if (strcmp(k, "app_switch") == 0) {
            g_conf.app_switch = (strcmp(v, "0") != 0) ? 1 : 0;
        } else if (strcmp(k, "app_interval") == 0) {
            int iv = atoi(v);
            if (iv < 1) iv = 1;
            if (iv > 10) iv = 10;
            g_conf.app_interval = iv;
        } else if (strcmp(k, "home_res") == 0) {
            strncpy(g_conf.home_res, v, sizeof(g_conf.home_res) - 1);
        } else if (strcmp(k, "ltpo_mode") == 0) {
            if (strcmp(v, "compat") == 0 || strcmp(v, "disable") == 0 ||
                strcmp(v, "hb") == 0 || strcmp(v, "keep") == 0) {
                strncpy(g_conf.ltpo_mode, v, sizeof(g_conf.ltpo_mode) - 1);
            }
        } else if (strcmp(k, "touch_mode") == 0) {
            if (strcmp(v, "auto") == 0 || strcmp(v, "240") == 0 ||
                strcmp(v, "300") == 0 || strcmp(v, "stock") == 0) {
                strncpy(g_conf.touch_mode, v, sizeof(g_conf.touch_mode) - 1);
            }
        }
    }
    fclose(fp);
}

static void load_rules(void) {
    g_nrules = 0;
    FILE *fp = fopen(g_apps_path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp) && g_nrules < MAX_RULES) {
        trim_ws(line);
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *pkg = line;
        char *val = eq + 1;
        trim_ws(pkg);
        trim_ws(val);
        if (pkg[0] && val[0] && isdigit((unsigned char)val[0])) {
            strncpy(g_rules[g_nrules].pkg, pkg, sizeof(g_rules[g_nrules].pkg) - 1);
            g_rules[g_nrules].pkg[sizeof(g_rules[g_nrules].pkg) - 1] = '\0';
            g_rules[g_nrules].mode_id = atoi(val);
            g_nrules++;
        }
    }
    fclose(fp);
}

static void load_all_configs(void) {
    load_rates();
    load_settings();
    load_rules();
}

/* ---------------- State Export ---------------- */

static void write_state(void) {
    int dyn_fps = read_sysfs_int(&g_fd_dyn_fps, DYN_FPS_PATH);
    char buf[512];
    char cur_s[24] = "", tgt_s[24] = "";
    if (g_cur_id >= 0) snprintf(cur_s, sizeof(cur_s), "%d", g_cur_id);
    if (g_target_id >= 0) snprintf(tgt_s, sizeof(tgt_s), "%d", g_target_id);

    snprintf(buf, sizeof(buf),
             "cur_id=%s\n"
             "target=%s\n"
             "app=%s\n"
             "error=%d\n"
             "actual_fps=%d\n"
             "lock_fps=%d\n"
             "ltpo=%s\n"
             "touch=%s\n"
             "touch_hz=%d\n",
             cur_s, tgt_s, g_cur_app, g_last_error,
             dyn_fps > 0 ? dyn_fps : 0,
             g_lock_fps,
             g_conf.ltpo_mode,
             g_conf.touch_mode,
             g_cur_touch_hz > 0 ? g_cur_touch_hz : 0);
    write_file_atomic(g_state_path, buf);
}

/* ---------------- Focused Foreground App Detection ---------------- */

static int is_valid_app_pkg(const char *pkg) {
    if (!pkg || !pkg[0] || !strchr(pkg, '.')) return 0;
    if (strcmp(pkg, "null") == 0 ||
        strstr(pkg, "NotificationShade") != NULL ||
        strstr(pkg, "StatusBar") != NULL ||
        strstr(pkg, "InputMethod") != NULL) {
        return 0;
    }
    return 1;
}

static int extract_pkg_from_token(const char *line, char *out, size_t sz) {
    const char *u = strstr(line, " u0 ");
    if (!u) return 0;
    u += 4;
    while (*u == ' ') u++;
    const char *slash = strchr(u, '/');
    if (!slash || slash <= u) return 0;
    size_t len = (size_t)(slash - u);
    if (len == 0 || len >= sz) return 0;
    for (size_t i = 0; i < len; i++) {
        char c = u[i];
        if (!isalnum((unsigned char)c) && c != '.' && c != '_') return 0;
    }
    memcpy(out, u, len);
    out[len] = '\0';
    if (!is_valid_app_pkg(out)) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

/* Extract task ID from "ActivityRecord{... t3768}" -> 3768, or -1 if absent */
static int extract_tid_from_focused(const char *line) {
    const char *p = strstr(line, " t");
    while (p) {
        const char *d = p + 2;
        if (isdigit((unsigned char)*d)) {
            char *end = NULL;
            long v = strtol(d, &end, 10);
            if (end && (*end == '}' || *end == ' ' || *end == '\0' || *end == '\r' || *end == '\n') && v >= 0) {
                return (int)v;
            }
        }
        p = strstr(p + 2, " t");
    }
    return -1;
}

/* Extract fallback package name from "* Task{... A=10439:com.agy ...}" or "I=com.miui.home/.Launcher" */
static int extract_pkg_from_task_line(const char *line, char *out, size_t sz) {
    out[0] = '\0';
    const char *p = strstr(line, " A=");
    if (p) {
        p += 3;
        const char *q = p;
        while (*q && isdigit((unsigned char)*q)) q++;
        if (q > p && *q == ':') p = q + 1;
        size_t len = 0;
        while (p[len] && (isalnum((unsigned char)p[len]) || p[len] == '.' || p[len] == '_')) {
            len++;
        }
        if (len > 0 && len < sz) {
            memcpy(out, p, len);
            out[len] = '\0';
            if (is_valid_app_pkg(out)) return 1;
            out[0] = '\0';
        }
    }
    p = strstr(line, " I=");
    if (p) {
        p += 3;
        const char *slash = strchr(p, '/');
        if (slash && slash > p) {
            size_t len = (size_t)(slash - p);
            if (len > 0 && len < sz) {
                int ok = 1;
                for (size_t i = 0; i < len; i++) {
                    char c = p[i];
                    if (!isalnum((unsigned char)c) && c != '.' && c != '_') {
                        ok = 0;
                        break;
                    }
                }
                if (ok) {
                    memcpy(out, p, len);
                    out[len] = '\0';
                    if (is_valid_app_pkg(out)) return 1;
                    out[0] = '\0';
                }
            }
        }
    }
    return 0;
}

/* Resolve effective target FPS for a given package (used to avoid split-screen focus ping-pong) */
static int resolve_pkg_target_fps(const char *pkg) {
    int id = -1;
    if (g_conf.app_switch && g_nrules > 0 && pkg && pkg[0]) {
        int rid = find_rule_mode(pkg);
        if (rid >= 0 && find_rate_by_id(rid)) id = rid;
    }
    if (id < 0 && g_conf.global_id >= 0 && find_rate_by_id(g_conf.global_id)) {
        id = g_conf.global_id;
    }
    const rate_t *r = find_rate_by_id(id);
    return r ? r->fps : 120;
}

/* Parse foreground app package, visible freeform/multi-window task hierarchy, AND WindowManager
 * mAwake state in a single `dumpsys window displays` call (zero extra fork!).
 * - Freeform / PiP Main-App Lock: when a floating small window (`mode=freeform`/`mode=pinned`)
 *   is focused over a visible fullscreen main app, keep the fullscreen main app's package so
 *   tapping between small window and main app NEVER triggers mid-composition DMS clock/PHY
 *   switches (eliminates mixed-refresh-rate small-window flicker).
 * - Split-Screen Max-FPS Lock: when >=2 `mode=multi-window` apps are visible side-by-side, lock
 *   to the pane with the highest resolved target FPS (tie-break: keep g_cur_app) so tapping panes
 *   never ping-pongs refresh rates.
 * - mAwake=true  : Screen is awake (Desktop, Apps, OR lit Lockscreen — lockscreen untouched!)
 * - mAwake=false : Device entered sleep / Fullscreen AOD dim-down (~6-8s BEFORE Doze/LP1!) */
static void query_window_state(char *out_pkg, size_t sz, int *out_awake) {
    if (out_pkg && sz > 0) out_pkg[0] = '\0';
    if (out_awake) *out_awake = -1;
    FILE *fp = popen("/system/bin/dumpsys window displays 2>/dev/null", "r");
    if (!fp) return;

    char line[512];
    char focused_pkg[160] = "";
    char fallback[160] = "";
    int focused_tid = -1;
    int need_pkg = (out_pkg != NULL && sz > 0);
    int in_disp0 = 0;

    enum { TMODE_NONE = 0, TMODE_FREEFORM, TMODE_FULLSCREEN, TMODE_MULTIWIN };
    int cur_tmode = TMODE_NONE;
    int cur_slot = -1;
    int cur_owns_opaque = 0;
    int cur_owns_any = 0;
    int cur_owns_home = 0;
    int cur_got_act = 0;

    char ff_pkgs[8][160];
    int  ff_tids[8];
    int  n_ff = 0;

    char mw_pkgs[4][160];
    int  mw_tids[4];
    int  n_mw = 0;

    char fs_opaque_pkg[160] = "";
    char fs_any_pkg[160] = "";
    char fs_home_pkg[160] = "";

    while (fgets(line, sizeof(line), fp)) {
        const char *dm = strstr(line, "Display: mDisplayId=");
        if (dm) {
            int did = atoi(dm + 20);
            if (did == 0) {
                in_disp0 = 1;
            } else if (in_disp0) {
                break; /* Stop at secondary/virtual displays */
            }
            continue;
        }

        if (need_pkg) {
            if (!focused_pkg[0] && strstr(line, "mFocusedApp=")) {
                if (extract_pkg_from_token(line, focused_pkg, sizeof(focused_pkg))) {
                    focused_tid = extract_tid_from_focused(line);
                }
            } else if (!fallback[0] && strstr(line, "mCurrentFocus=")) {
                extract_pkg_from_token(line, fallback, sizeof(fallback));
            } else if (strstr(line, "* Task{")) {
                cur_tmode = TMODE_NONE;
                cur_slot = -1;
                cur_owns_opaque = 0;
                cur_owns_any = 0;
                cur_owns_home = 0;
                cur_got_act = 0;

                if (strstr(line, "visible=true") && !strstr(line, "sz=0")) {
                    int tid = -1;
                    const char *hp = strstr(line, " #");
                    if (hp && isdigit((unsigned char)hp[2])) tid = atoi(hp + 2);
                    char tpkg[160] = "";
                    extract_pkg_from_task_line(line, tpkg, sizeof(tpkg));

                    if (strstr(line, "mode=freeform") || strstr(line, "mode=pinned")) {
                        if (n_ff < 8) {
                            cur_tmode = TMODE_FREEFORM;
                            cur_slot = n_ff;
                            ff_tids[n_ff] = tid;
                            strncpy(ff_pkgs[n_ff], tpkg, sizeof(ff_pkgs[n_ff]) - 1);
                            ff_pkgs[n_ff][sizeof(ff_pkgs[n_ff]) - 1] = '\0';
                            n_ff++;
                        }
                    } else if (strstr(line, "mode=fullscreen")) {
                        cur_tmode = TMODE_FULLSCREEN;
                        int is_home = (strstr(line, "type=home") != NULL) ? 1 : 0;
                        int is_opaque = (strstr(line, "translucent=false") != NULL) ? 1 : 0;
                        if (is_home) {
                            if (!fs_home_pkg[0]) {
                                cur_owns_home = 1;
                                if (tpkg[0]) {
                                    strncpy(fs_home_pkg, tpkg, sizeof(fs_home_pkg) - 1);
                                    fs_home_pkg[sizeof(fs_home_pkg) - 1] = '\0';
                                }
                            }
                        } else {
                            if (is_opaque && !fs_opaque_pkg[0]) {
                                cur_owns_opaque = 1;
                                if (tpkg[0]) {
                                    strncpy(fs_opaque_pkg, tpkg, sizeof(fs_opaque_pkg) - 1);
                                    fs_opaque_pkg[sizeof(fs_opaque_pkg) - 1] = '\0';
                                }
                            }
                            if (!fs_any_pkg[0]) {
                                cur_owns_any = 1;
                                if (tpkg[0]) {
                                    strncpy(fs_any_pkg, tpkg, sizeof(fs_any_pkg) - 1);
                                    fs_any_pkg[sizeof(fs_any_pkg) - 1] = '\0';
                                }
                            }
                        }
                    } else if (strstr(line, "mode=multi-window")) {
                        if (n_mw < 4 && (tpkg[0] || !strstr(line, "name="))) {
                            cur_tmode = TMODE_MULTIWIN;
                            cur_slot = n_mw;
                            mw_tids[n_mw] = tid;
                            strncpy(mw_pkgs[n_mw], tpkg, sizeof(mw_pkgs[n_mw]) - 1);
                            mw_pkgs[n_mw][sizeof(mw_pkgs[n_mw]) - 1] = '\0';
                            n_mw++;
                        }
                    }
                }
            } else if (cur_tmode != TMODE_NONE && !cur_got_act && strstr(line, "* ActivityRecord{")) {
                char apkg[160] = "";
                if (extract_pkg_from_token(line, apkg, sizeof(apkg))) {
                    cur_got_act = 1;
                    if (cur_tmode == TMODE_FREEFORM && cur_slot >= 0) {
                        strncpy(ff_pkgs[cur_slot], apkg, sizeof(ff_pkgs[cur_slot]) - 1);
                        ff_pkgs[cur_slot][sizeof(ff_pkgs[cur_slot]) - 1] = '\0';
                    } else if (cur_tmode == TMODE_MULTIWIN && cur_slot >= 0) {
                        strncpy(mw_pkgs[cur_slot], apkg, sizeof(mw_pkgs[cur_slot]) - 1);
                        mw_pkgs[cur_slot][sizeof(mw_pkgs[cur_slot]) - 1] = '\0';
                    } else if (cur_tmode == TMODE_FULLSCREEN) {
                        if (cur_owns_home) {
                            strncpy(fs_home_pkg, apkg, sizeof(fs_home_pkg) - 1);
                            fs_home_pkg[sizeof(fs_home_pkg) - 1] = '\0';
                        }
                        if (cur_owns_opaque) {
                            strncpy(fs_opaque_pkg, apkg, sizeof(fs_opaque_pkg) - 1);
                            fs_opaque_pkg[sizeof(fs_opaque_pkg) - 1] = '\0';
                        }
                        if (cur_owns_any) {
                            strncpy(fs_any_pkg, apkg, sizeof(fs_any_pkg) - 1);
                            fs_any_pkg[sizeof(fs_any_pkg) - 1] = '\0';
                        }
                    }
                }
            }
        }

        const char *aw = strstr(line, "mAwake=");
        if (aw) {
            if (out_awake) {
                if (strncmp(aw + 7, "true", 4) == 0) *out_awake = 1;
                else if (strncmp(aw + 7, "false", 5) == 0) *out_awake = 0;
            }
            break; /* Display 0 mFocusedApp + all visible tasks are always above mAwake= */
        }
    }
    pclose(fp);

    if (!need_pkg) return;

    const char *chosen = focused_pkg[0] ? focused_pkg : fallback;

    /* Pick highest-FPS pane among visible split-screen multi-window tasks */
    const char *best_mw = NULL;
    int best_mw_fps = -1;
    int valid_mw = 0;
    for (int i = 0; i < n_mw; i++) {
        if (!mw_pkgs[i][0]) continue;
        valid_mw++;
        int fps = resolve_pkg_target_fps(mw_pkgs[i]);
        if (fps > best_mw_fps ||
            (fps == best_mw_fps && g_cur_app[0] && strcmp(mw_pkgs[i], g_cur_app) == 0)) {
            best_mw_fps = fps;
            best_mw = mw_pkgs[i];
        }
    }

    /* 1. Freeform / PiP Main-App Lock: keep fullscreen main app's rate whenever a floating
     *    small window is focused over it (prevents mixed-rate focus ping-pong flicker!) */
    const char *main_bg = fs_opaque_pkg[0] ? fs_opaque_pkg :
                          (fs_any_pkg[0] ? fs_any_pkg :
                          (fs_home_pkg[0] ? fs_home_pkg : best_mw));
    if (n_ff > 0 && main_bg && main_bg[0]) {
        int focus_in_ff = (!chosen[0]) ? 1 : 0;
        for (int i = 0; i < n_ff && !focus_in_ff; i++) {
            if (focused_tid >= 0 && ff_tids[i] == focused_tid) focus_in_ff = 1;
            else if (ff_pkgs[i][0] && strcmp(chosen, ff_pkgs[i]) == 0) focus_in_ff = 1;
        }
        if (focus_in_ff) {
            chosen = main_bg;
        }
    } else if (valid_mw >= 2 && best_mw && best_mw[0]) {
        /* 2. Split-Screen Max-FPS Lock: never ping-pong when tapping top vs bottom pane */
        int focus_in_mw = 0;
        for (int i = 0; i < n_mw && !focus_in_mw; i++) {
            if (focused_tid >= 0 && mw_tids[i] == focused_tid) focus_in_mw = 1;
            else if (mw_pkgs[i][0] && strcmp(chosen, mw_pkgs[i]) == 0) focus_in_mw = 1;
        }
        if (focus_in_mw) {
            chosen = best_mw;
        }
    }

    if (chosen && chosen[0]) {
        strncpy(out_pkg, chosen, sz - 1);
        out_pkg[sz - 1] = '\0';
    }
}

static void query_foreground_app(char *out, size_t sz) {
    query_window_state(out, sz, NULL);
}

static int is_aod_sleep_active(void) {
    int awake = -1;
    query_window_state(NULL, 0, &awake);
    return (awake == 0) ? 1 : 0;
}

/* ---------------- Stepped Switching Core ---------------- */

static int need_31117_lock(const rate_t *r) {
    if (!r) return 0;
    if (strcmp(g_conf.ltpo_mode, "keep") == 0) return 0;
    if (strcmp(g_conf.ltpo_mode, "disable") == 0) return 1;
    if (strcmp(g_conf.ltpo_mode, "hb") == 0) return (r->fps > 132) ? 1 : 0;
    /* compat: lock OC tiers (>120Hz or marked overclock), native tiers keep HyperOS LTPO */
    return (r->is_oc || r->fps > 120) ? 1 : 0;
}

static int cmp_ord_asc(const void *a, const void *b) {
    const rate_t *ra = *(const rate_t * const *)a;
    const rate_t *rb = *(const rate_t * const *)b;
    if (ra->ord != rb->ord) return ra->ord - rb->ord;
    return ra->fps - rb->fps;
}

static int cmp_ord_desc(const void *a, const void *b) {
    return -cmp_ord_asc(a, b);
}

static int collect_oc_seq(int w, int h, int from_ord, int to_ord,
                          const rate_t **out, int max_out) {
    const rate_t *tmp[MAX_RATES];
    int n = 0;
    for (int i = 0; i < g_nrates; i++) {
        const rate_t *r = &g_rates[i];
        if (r->w != w || r->h != h || !r->is_oc || r->ord <= 0) continue;
        if (from_ord < to_ord) {
            if (r->ord > from_ord && r->ord <= to_ord) tmp[n++] = r;
        } else if (from_ord > to_ord) {
            if (r->ord < from_ord && r->ord >= to_ord) tmp[n++] = r;
        }
    }
    qsort(tmp, (size_t)n, sizeof(tmp[0]),
          (from_ord < to_ord) ? cmp_ord_asc : cmp_ord_desc);
    if (n > max_out) n = max_out;
    for (int i = 0; i < n; i++) out[i] = tmp[i];
    return n;
}

static void push_step(const rate_t **steps, int *n, const rate_t *r) {
    if (!r || *n >= MAX_STEPS) return;
    if (*n > 0 && steps[*n - 1]->id == r->id) return;
    steps[(*n)++] = r;
}

static int build_step_sequence(const rate_t *cur, const rate_t *tgt, int force_wake,
                               const rate_t **steps) {
    int n = 0;
    if (!tgt) return 0;

    if (force_wake && (tgt->is_oc || tgt->fps > 120)) {
        /* If panel woke at <=120Hz (e.g. HyperOS dropped during AOD/doze), climb cleanly to target.
         * Skip redundant 120Hz rung if already locked at 120Hz normal so wake recovery finishes
         * before the backlight ramp completes (~150-180ms total). */
        if (!cur || (!cur->is_oc && cur->fps <= 120)) {
            const rate_t *b = find_base_for_res(tgt->w, tgt->h);
            int already_120_normal = (cur && cur->fps == 120 && g_lock_fps == 120 &&
                                      cur->w == tgt->w && cur->h == tgt->h);
            if (b && !already_120_normal) push_step(steps, &n, b);
            const rate_t *oc[MAX_STEPS];
            int noc = collect_oc_seq(tgt->w, tgt->h, 0, tgt->ord, oc, MAX_STEPS);
            for (int i = 0; i < noc; i++) push_step(steps, &n, oc[i]);
            push_step(steps, &n, tgt);
            return n;
        }
    }

    int same_res = (cur && cur->w == tgt->w && cur->h == tgt->h);

    if (cur && cur->is_oc && tgt->is_oc && same_res) {
        const rate_t *oc[MAX_STEPS];
        int noc = collect_oc_seq(tgt->w, tgt->h, cur->ord, tgt->ord, oc, MAX_STEPS);
        for (int i = 0; i < noc; i++) push_step(steps, &n, oc[i]);
        push_step(steps, &n, tgt);
        return n;
    }

    /* Step 1: If currently in OC (or >120Hz), safely descend cur's OC ladder -> cur's base(120) */
    if (cur && (cur->is_oc || cur->fps > 120)) {
        if (cur->is_oc && cur->ord > 0) {
            const rate_t *oc[MAX_STEPS];
            int noc = collect_oc_seq(cur->w, cur->h, cur->ord, 0, oc, MAX_STEPS);
            for (int i = 0; i < noc; i++) push_step(steps, &n, oc[i]);
        }
        /* Hardware guardrail: ensure 132Hz bridge if descending from >132Hz to <=120Hz */
        const rate_t *r132 = find_rate_res_fps(cur->w, cur->h, 132);
        if (cur->fps > 132) {
            int has132 = 0;
            for (int i = 0; i < n; i++) if (steps[i]->fps == 132) has132 = 1;
            if (r132 && !has132) push_step(steps, &n, r132);
        }
        const rate_t *cb = find_base_for_res(cur->w, cur->h);
        if (cb) push_step(steps, &n, cb);
    }

    /* Step 2: Cross-resolution native target -> land on target resolution's base(120) first */
    if (cur && !same_res && !tgt->is_oc && tgt->fps < 120) {
        const rate_t *tb = find_base_for_res(tgt->w, tgt->h);
        if (tb) push_step(steps, &n, tb);
    }

    /* Step 3: Target is OC -> climb from target base(120) up OC ladder */
    if (tgt->is_oc || tgt->fps > 120) {
        const rate_t *tb = find_base_for_res(tgt->w, tgt->h);
        if (tb) push_step(steps, &n, tb);
        if (tgt->is_oc && tgt->ord > 0) {
            const rate_t *oc[MAX_STEPS];
            int noc = collect_oc_seq(tgt->w, tgt->h, 0, tgt->ord, oc, MAX_STEPS);
            for (int i = 0; i < noc; i++) push_step(steps, &n, oc[i]);
        }
        push_step(steps, &n, tgt);
    } else {
        /* Target is native: if descending from >=132Hz to <120Hz, ensure 120Hz base precedes it */
        if (cur && cur->fps >= 132 && tgt->fps < 120) {
            const rate_t *tb = find_base_for_res(tgt->w, tgt->h);
            if (tb) push_step(steps, &n, tb);
        }
        push_step(steps, &n, tgt);
    }

    /* Drop leading element if it equals cur (unless it's the only step) */
    if (cur && n > 1 && steps[0]->id == cur->id) {
        memmove(&steps[0], &steps[1], (size_t)(n - 1) * sizeof(steps[0]));
        n--;
    }
    return n;
}

static void safe_release_to_system(void) {
    const rate_t *cur = find_rate_by_id(g_cur_id);
    int dyn_fps = read_sysfs_int(&g_fd_dyn_fps, DYN_FPS_PATH);
    int cur_fps = (cur ? cur->fps : (dyn_fps > 0 ? dyn_fps : g_lock_fps));

    set_system_peak_bounds(120);

    /* Safely descend from HB/OC (165->144->132->120) before releasing 31117 */
    if (cur_fps > 120 || g_lock_fps > 120) {
        if (cur_fps > 144 || g_lock_fps > 144) {
            sf_call_31117(144);
            wait_hw_fps_settle(144, 120, 20);
        }
        if (cur_fps > 132 || g_lock_fps > 132) {
            sf_call_31117(132);
            wait_hw_fps_settle(132, 260, 40);
        }
        sf_call_31117(120);
        wait_hw_fps_settle(120, 200, 30);
    }
    if (g_lock_fps != 0) {
        sf_call_31117(0);
    }
    sf_call_1035(-1);
    restore_orig_settings();
    usleep(50000);
    drain_disp_events(NULL, NULL, NULL, NULL, NULL);

    int aid = -1, aw = 0, ah = 0, afps = 0;
    sf_read_active_mode(&aid, &aw, &ah, &afps);
    if (aid >= 0) g_cur_id = aid;
    g_target_id = -1;
    g_last_error = 0;
    sync_touch_rate(afps > 0 ? afps : 120, 0);
    write_state();
}

/* Two-stage Fullscreen AOD & Doze (LP1/LP2) protection (v6.1-haotian.16):
 *   Stage 1 (fast_doze == 0, pre-Doze Fullscreen AOD while Power mode == On):
 *     - Triggered ~0.1s after lock via backlight-dimming + mAwake=false check, deferred 3.0s
 *       (800ms after a locked AOD pulse) so short lock/unlock stays on 144Hz while still finishing
 *       >2.5s BEFORE LP1 (~6.2s)!
 *     - Checks is_aod_sleep_active() before every rung; if user wakes/unlocks mid-descent, aborts
 *       immediately (returns 0) so the caller climbs straight back to target OC!
 *     - Steps HB(>1.5G) -> 132 -> 120 -> 60 cleanly while Power mode == On and locks 31117=60
 *       (6d 01): prevents HyperOS from forcibly injecting `power mode 3->3, fps 120->60` inside
 *       LP1 (observed on OFF->ON+LP1 in live dmesg) AND blocks HyperCeiler 165Hz snapback!
 *       Works seamlessly on BOTH fullspeed (1286M) and unified (1564.8M, zero clock drop!) KOs.
 *   Stage 2 (fast_doze == 1, real kernel Doze / Doze_Suspend / Off via MI_DISP_EVENT_POWER > 0):
 *     - NEVER injects SF 31117=60 (6d 01) inside an active LP1/LP2 Idle-Mode DDIC!
 *     - When Stage 1 already locked 60Hz or 120Hz (dyn_fps <= 120), Stage 2 is a pure zero-command
 *       no-op and enters infinite poll(-1) sleep (0.00% CPU).
 *     - Emergency fallback only if screen powered off directly while still >120Hz: steps down to
 *       120Hz (31117=120) without injecting 60Hz inside LP1. */
static int enter_aod_safe_mode(const char *reason, int fast_doze) {
    if (strcmp(g_conf.ltpo_mode, "keep") == 0) return 1;

    g_downshift_pending_id = -1;
    g_downshift_since_ms = 0;

    int dyn_fps = read_sysfs_int(&g_fd_dyn_fps, DYN_FPS_PATH);
    if (fast_doze) {
        if ((g_lock_fps == 60 || g_lock_fps == 120) && dyn_fps <= 120) {
            return 1; /* Already safely locked at 60/120Hz; zero commands inside LP1/LP2! */
        }
    } else {
        if (g_lock_fps == 60 && dyn_fps > 0 && dyn_fps <= 60) {
            g_aod_entry_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
            return 1; /* Already safely locked at pre-LP1 60Hz (6d 01) */
        }
        if (!is_aod_sleep_active()) return 0;
    }

    int cur_fps = (dyn_fps > 0) ? dyn_fps : g_lock_fps;
    int from_hb = (cur_fps > 132 || g_lock_fps > 132);

    /* Safe stepped descent from HB (>1.5Gbps) -> 132 -> 120 */
    if (cur_fps > 144 || g_lock_fps > 144) {
        if (!fast_doze && !is_aod_sleep_active()) return 0;
        sf_call_31117(144);
        if (fast_doze) {
            sf_kick_frame();
            usleep(60000);
        } else {
            wait_hw_fps_settle(144, 140, 20);
        }
    }
    if (from_hb) {
        if (!fast_doze && !is_aod_sleep_active()) return 0;
        sf_call_31117(132);
        if (fast_doze) {
            sf_kick_frame();
            usleep(100000);
        } else {
            wait_hw_fps_settle(132, 240, 30);
        }
    }
    if (cur_fps > 120 || g_lock_fps > 120) {
        if (!fast_doze && !is_aod_sleep_active()) return 0;
        sf_call_31117(120);
        if (fast_doze) {
            sf_kick_frame();
            usleep(80000);
        } else {
            wait_hw_fps_settle(120, 180, 30);
        }
    }

    if (!fast_doze && !is_aod_sleep_active()) return 0;

    sf_call_1035(-1);
    if (fast_doze) {
        sf_call_31117(120);
        g_cur_id = -1;
        g_aod_entry_bright = -1;
        drain_disp_events(NULL, NULL, NULL, NULL, NULL);
        write_state();

        char msg[240];
        snprintf(msg, sizeof(msg),
                 "%s：已安全锁至 120Hz (31117=120，不在 LP1/LP2 内强切 60Hz)",
                 reason ? reason : "息屏/Doze");
        log_msg(msg);
    } else {
        /* Still in Power mode == On (well before LP1): land cleanly on 60Hz (6d 01, same clock
         * as 120Hz) so HyperOS never has to inject 120->60 inside active LP1! */
        sf_call_31117(60);
        wait_hw_fps_settle(60, 120, 20);
        if (!is_aod_sleep_active()) return 0;

        g_cur_id = -1;
        g_aod_entry_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
        drain_disp_events(NULL, NULL, NULL, NULL, NULL);
        write_state();

        char msg[240];
        snprintf(msg, sizeof(msg),
                 "%s：已于 LP1 前安全切至 60Hz (6d 01, 31117=60) 防 LP1 内强插切频与跳 165Hz (不改动锁屏刷新率上限)",
                 reason ? reason : "全屏 AOD");
        log_msg(msg);
    }
    return 1;
}

static void apply_target_mode(int target_id, int force_wake) {
    if (!force_wake) g_drift_retries = 0;
    /* keep mode: release takeover and let HyperOS manage everything */
    if (strcmp(g_conf.ltpo_mode, "keep") == 0) {
        if (g_lock_fps != 0 || g_target_id >= 0 || g_last_peak_set >= 0) {
            safe_release_to_system();
            log_msg("LTPO 模式为保留系统控制，已释放 31117/1035 锁定");
        } else {
            int aid = -1, afps = 0;
            sf_read_active_mode(&aid, NULL, NULL, &afps);
            if (aid >= 0) g_cur_id = aid;
            g_target_id = -1;
            write_state();
        }
        return;
    }

    if (target_id < 0) {
        if (g_lock_fps != 0 || g_target_id >= 0) {
            safe_release_to_system();
            log_msg("无全局档位且离开规则应用，已恢复系统控制");
        } else {
            int aid = -1, afps = 0;
            sf_read_active_mode(&aid, NULL, NULL, &afps);
            if (aid >= 0) g_cur_id = aid;
            g_target_id = -1;
            write_state();
        }
        return;
    }

    const rate_t *tgt = find_rate_by_id(target_id);
    if (!tgt) {
        g_last_error = 1;
        write_state();
        return;
    }

    /* Refresh real active mode on first apply or wake (fast sysfs path on wake avoids ~60ms dumpsys) */
    int live_fps = read_sysfs_int(&g_fd_dyn_fps, DYN_FPS_PATH);
    if (force_wake && live_fps > 0) {
        const rate_t *fast_cur = find_rate_res_fps(tgt->w, tgt->h, live_fps);
        if (fast_cur) {
            g_cur_id = fast_cur->id;
        } else {
            int aid = -1, aw = 0, ah = 0, afps = 0;
            sf_read_active_mode(&aid, &aw, &ah, &afps);
            if (aid >= 0 && find_rate_by_id(aid)) g_cur_id = aid;
            if (afps > 0) live_fps = afps;
        }
    } else if (g_cur_id < 0 || force_wake) {
        int aid = -1, aw = 0, ah = 0, afps = 0;
        sf_read_active_mode(&aid, &aw, &ah, &afps);
        if (aid >= 0 && find_rate_by_id(aid)) {
            g_cur_id = aid;
        }
        if (afps > 0) live_fps = afps;
    }

    const rate_t *cur = find_rate_by_id(g_cur_id);
    int want_lock_final = need_31117_lock(tgt) ? tgt->fps : 0;

    if (cur && cur->id == tgt->id && g_lock_fps == want_lock_final) {
        if (!force_wake) {
            g_target_id = tgt->id;
            g_last_error = 0;
            sync_touch_rate(tgt->fps, 0);
            write_state();
            return;
        }
        /* Wake re-apply when panel already woke at exact target: refresh lock/bounds + touch in-place */
        if (live_fps == tgt->fps) {
            if (want_lock_final > 0) {
                set_system_peak_bounds(120);
                sf_call_31117(want_lock_final);
            } else {
                set_system_peak_bounds(tgt->fps);
                sf_call_1035(-1);
            }
            sync_touch_rate(tgt->fps, 1);
            g_target_id = tgt->id;
            g_last_error = 0;
            write_state();
            return;
        }
    }

    g_target_id = tgt->id;
    g_last_error = 0;
    if (!force_wake) write_state(); /* Report "切换中" to WebUI (skip extra I/O during fast NOLP pre-climb) */

    const rate_t *steps[MAX_STEPS];
    int nsteps = build_step_sequence(cur, tgt, force_wake, steps);
    if (nsteps <= 0) {
        steps[0] = tgt;
        nsteps = 1;
    }

    /* Update system & HyperOS secure refresh keys BEFORE stepping so DisplayModeDirector
     * propagates them before 31117(0) is ever called. Keeping <=120Hz prevents mUnsetFps snapback. */
    if (want_lock_final == 0) {
        set_system_peak_bounds(tgt->fps);
    } else {
        set_system_peak_bounds(120);
    }

    int prev_w   = cur ? cur->w   : tgt->w;
    int prev_h   = cur ? cur->h   : tgt->h;
    int prev_fps = cur ? cur->fps : (live_fps > 0 ? live_fps : 120);

    char path_str[256] = "";
    if (cur) snprintf(path_str, sizeof(path_str), "%d", cur->fps);

    int err = 0;
    for (int i = 0; i < nsteps; i++) {
        const rate_t *s = steps[i];
        int is_last = (i == nsteps - 1);
        int res_changed = (s->w != prev_w || s->h != prev_h);
        int fast_wake_up = (force_wake && !res_changed && s->fps > prev_fps && s->fps >= 120);

        char seg[24];
        snprintf(seg, sizeof(seg), "%s%d", path_str[0] ? "→" : "", s->fps);
        strncat(path_str, seg, sizeof(path_str) - strlen(path_str) - 1);

        if (res_changed) {
            /* Always settle at 120Hz and unlock 31117 before changing resolution via 1035 */
            if (g_lock_fps != 0) {
                sf_call_31117(0);
                usleep(50000);
            }
            if (sf_call_1035(s->id) != 0) err = 1;
            wait_hw_fps_settle(s->fps, 180, 40);
            if (is_last && want_lock_final > 0) {
                if (sf_call_31117_kick(want_lock_final) != 0) err = 1;
            }
        } else if (!is_last) {
            /* Intermediate rung on same resolution: prefer 31117 so 1035 never pins {normal} */
            if (s->fps >= 120 || g_lock_fps > 0) {
                if (g_lock_fps == 0 && prev_fps < 120 && s->fps > 120) {
                    sf_call_31117(120);
                    wait_hw_fps_settle(120, 120, 20);
                }
                if (fast_wake_up) {
                    if (sf_call_31117_kick(s->fps) != 0) err = 1;
                } else {
                    if (sf_call_31117(s->fps) != 0) err = 1;
                }
            } else {
                if (sf_call_1035(s->id) != 0) err = 1;
            }
        } else {
            /* Final step on same resolution */
            if (want_lock_final > 0) {
                if (g_lock_fps == 0 && prev_fps < 120 && s->fps > 120) {
                    sf_call_31117(120);
                    wait_hw_fps_settle(120, 120, 20);
                }
                if (sf_call_31117_kick(want_lock_final) != 0) err = 1;
                if (!force_wake && prev_fps > s->fps) {
                    wait_hw_fps_settle(s->fps, 120, 20);
                }
            } else {
                /* Native LTPO preserved (compat <=120Hz or hb <=132Hz):
                 * 1. If still locked above 120Hz while targeting <120Hz, commit 120@normal first.
                 * 2. Land cleanly on s->fps@normal via 31117 (60@normal 6d 01, NO LTPO 8c 00)
                 *    with quiet DPU Idle PC settle so PLL & DDIC lock cleanly at target rate.
                 * 3. Unlock 31117(0) AND clear 1035(-1) -> full native HyperOS LTPO! */
                if (g_lock_fps > 120 && s->fps < 120) {
                    sf_call_31117(120);
                    wait_hw_fps_settle(120, 240, 40);
                }
                if (g_lock_fps != 0 || s->fps < 120) {
                    if (sf_call_31117(s->fps) != 0) err = 1;
                    wait_hw_fps_settle(s->fps, (s->fps < 120) ? 180 : 200, 40);
                    sf_call_31117(0);
                    sf_call_1035(-1);
                    usleep(60000);
                } else {
                    sf_call_1035(-1);
                    usleep(50000);
                }
                /* Post-unlock guard using instantaneous dynamic_fps (never stale moving-average hw_vsync) */
                int chk_fps = read_sysfs_int(&g_fd_dyn_fps, DYN_FPS_PATH);
                if (chk_fps > 132 && s->fps <= 120) {
                    sf_call_31117(132);
                    wait_hw_fps_settle(132, 260, 40);
                    sf_call_31117(120);
                    wait_hw_fps_settle(120, 240, 40);
                    if (s->fps < 120) {
                        sf_call_31117(s->fps);
                        wait_hw_fps_settle(s->fps, 180, 40);
                    }
                    sf_call_31117(0);
                    sf_call_1035(-1);
                    usleep(60000);
                } else if (chk_fps > s->fps) {
                    sf_call_1035(s->id);
                    usleep(40000);
                }
            }
        }

        /* Settle between rungs:
         * - Dark-NOLP wake pre-climb (fast_wake_up): frame was already kicked atomically by
         *   sf_call_31117_kick() and haotian_disp_oc runs synchronous PLL-off PHY re-init, so
         *   65ms at 132Hz locks 144Hz in ~117ms — BEFORE desktop renders or backlight ramps!
         * - Normal active switching: full DPU Idle PC quiet settles (180..260ms). */
        if (!is_last && !res_changed) {
            const rate_t *next = steps[i + 1];
            if (fast_wake_up) {
                if (s->fps == 132 && next->fps > 132) {
                    usleep(65000);
                } else if (s->fps == 120 && next->fps >= 132) {
                    usleep(35000);
                } else {
                    usleep(45000);
                }
            } else if (prev_fps > 132 && s->fps == 132 && next->fps <= 120) {
                wait_hw_fps_settle(132, 260, 40); /* Critical HB(1564.8M) -> LB(1436.8M) settle */
            } else if (prev_fps >= 132 && s->fps == 120 && next->fps < 120) {
                wait_hw_fps_settle(120, 240, 40); /* Separate 1436.8M->1286M from 6d 00->6d 01 */
            } else if (prev_fps > s->fps) {
                wait_hw_fps_settle(s->fps, 140, 20);
            } else if (s->fps > prev_fps && s->fps == 132 && next->fps > 132) {
                wait_hw_fps_settle(132, 200, 30); /* Separate 1286M->1436.8M from LB->HB 1564.8M */
            } else if (s->fps > prev_fps && s->fps == 120 && next->fps >= 132) {
                wait_hw_fps_settle(120, 180, 30); /* Separate 6d 01->6d 00 from 1286M->1436.8M */
            } else if (s->fps > prev_fps && s->fps <= 144) {
                wait_hw_fps_settle(s->fps, 140, 20);
            } else {
                wait_hw_fps_settle(s->fps, 100, 20);
            }
        }

        prev_w = s->w;
        prev_h = s->h;
        prev_fps = s->fps;
    }

    if (!force_wake) usleep(30000);
    drain_disp_events(NULL, NULL, NULL, NULL, NULL);

    /* Link Synaptics TCM2 touch report rate to effective target Hz */
    sync_touch_rate(tgt->fps, force_wake);

    g_cur_id = tgt->id;
    g_last_error = err;
    write_state();

    double final_hw = read_hw_vsync_fps();
    int is_app_rule = (g_conf.app_switch && g_cur_app[0] && find_rule_mode(g_cur_app) == tgt->id);
    char msg[420];
    snprintf(msg, sizeof(msg),
             "已切换到档位 %d (%dHz %dx%d, 路径:%s, 31117=%d, 实测=%.1fHz, 触控=%s%s%s%s)",
             tgt->id, tgt->fps, tgt->w, tgt->h, path_str, g_lock_fps,
             final_hw > 0.0 ? final_hw : 0.0,
             g_cur_touch_hz > 0 ? (g_cur_touch_hz == 300 ? "300Hz" : "240Hz") : "stock",
             force_wake ? ", 亮屏重设" : "",
             is_app_rule ? ", 应用:" : "",
             is_app_rule ? g_cur_app : "");
    log_msg(msg);
}

static int resolve_desired_target_id(void) {
    if (strcmp(g_conf.ltpo_mode, "keep") == 0) return -1;
    if (g_conf.app_switch && g_nrules > 0 && g_cur_app[0]) {
        int rid = find_rule_mode(g_cur_app);
        if (rid >= 0 && find_rate_by_id(rid)) return rid;
    }
    if (g_conf.global_id >= 0 && find_rate_by_id(g_conf.global_id)) {
        return g_conf.global_id;
    }
    return -1;
}

static int handle_inotify_events(void) {
    char buf[1024] __attribute__((aligned(8)));
    int changed = 0;
    for (;;) {
        ssize_t n = read(g_fd_inotify, buf, sizeof(buf));
        if (n <= 0) break;
        ssize_t off = 0;
        while (off < n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
            if (ev->len > 0) {
                if (strcmp(ev->name, "rev") == 0 ||
                    strcmp(ev->name, "settings.conf") == 0 ||
                    strcmp(ev->name, "rates.conf") == 0 ||
                    strcmp(ev->name, "apps.conf") == 0) {
                    changed = 1;
                }
            }
            off += (ssize_t)(sizeof(*ev) + ev->len);
        }
    }
    if (changed) {
        usleep(20000); /* Coalesce write + rev bump */
        load_all_configs();
        g_downshift_pending_id = -1;
        g_downshift_since_ms = 0;
        if (g_screen_on && !g_in_aod_layer) {
            if (g_conf.app_switch && g_nrules > 0) {
                query_foreground_app(g_cur_app, sizeof(g_cur_app));
            } else {
                g_cur_app[0] = '\0';
            }
            int want = resolve_desired_target_id();
            /* Force touch re-sync if touch_mode changed even when display tier stayed identical */
            const rate_t *r = find_rate_by_id(want >= 0 ? want : g_cur_id);
            if (r) sync_touch_rate(r->fps, 1);
            apply_target_mode(want, 0);
        }
    }
    return changed;
}

/* ---------------- Main Event Loop ---------------- */

int main(int argc, char **argv) {
    if (argc >= 2 && argv[1][0]) {
        strncpy(g_mod_dir, argv[1], sizeof(g_mod_dir) - 1);
    }
    if (argc >= 3 && argv[2][0]) {
        strncpy(g_data_dir, argv[2], sizeof(g_data_dir) - 1);
    }

    mkdir(g_data_dir, 0755);
    snprintf(g_rates_path, sizeof(g_rates_path), "%s/rates.conf", g_data_dir);
    snprintf(g_conf_path,  sizeof(g_conf_path),  "%s/settings.conf", g_data_dir);
    snprintf(g_apps_path,  sizeof(g_apps_path),  "%s/apps.conf", g_data_dir);
    snprintf(g_state_path, sizeof(g_state_path), "%s/state.conf", g_data_dir);
    snprintf(g_log_path,   sizeof(g_log_path),   "%s/run.log", g_data_dir);
    snprintf(g_orig_path,  sizeof(g_orig_path),  "%s/orig.conf", g_data_dir);
    snprintf(g_mod_ltpo_path, sizeof(g_mod_ltpo_path), "%s/ltpo_mode", g_mod_dir);

    signal(SIGTERM, on_sigterm);
    signal(SIGINT,  on_sigterm);
    signal(SIGUSR1, on_sigusr1);
    signal(SIGPIPE, SIG_IGN);

    handoff_from_ltpo_tierd();

    g_fd_disp = open_mi_disp_events();
    g_fd_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_fd_inotify >= 0) {
        inotify_add_watch(g_fd_inotify, g_data_dir, IN_CLOSE_WRITE | IN_MOVED_TO);
    }

    load_all_configs();

    /* Sanitize stale >120Hz settings (system & HyperOS secure) immediately on startup
     * so MiSurfaceFlingerImpl::mUnsetFps stays <=120Hz and never snaps back to 144/165Hz */
    if (strcmp(g_conf.ltpo_mode, "keep") != 0) {
        char p1[32], p2[32], p3[32];
        read_setting_ns("system", "peak_refresh_rate", p1, sizeof(p1));
        read_setting_ns("secure", "miui_refresh_rate", p2, sizeof(p2));
        read_setting_ns("secure", "user_refresh_rate", p3, sizeof(p3));
        if (strtod(p1, NULL) > 120.5 || strtod(p2, NULL) > 120.5 || strtod(p3, NULL) > 120.5) {
            set_system_peak_bounds(120);
        }
    }

    /* Detect if panel is already locked in OC (>120Hz) from before daemon restart */
    int init_aid = -1, init_afps = 0;
    sf_read_active_mode(&init_aid, NULL, NULL, &init_afps);
    if (init_aid >= 0 && find_rate_by_id(init_aid)) {
        g_cur_id = init_aid;
        if (init_afps > 120) g_lock_fps = init_afps;
    }

    g_screen_on = is_screen_awake(-1);
    g_last_power_val = g_screen_on ? 0 : 1;
    g_in_aod_layer = g_screen_on ? is_aod_sleep_active() : 0;

    char start_msg[256];
    snprintf(start_msg, sizeof(start_msg),
             "haotian_astra_d 启动 (rates=%d, global=%d, rules=%d, ltpo=%s, touch=%s, cur=%d, disp_ev=%s)",
             g_nrates, g_conf.global_id, g_nrules, g_conf.ltpo_mode, g_conf.touch_mode,
             g_cur_id, g_fd_disp >= 0 ? "ok" : "fallback");
    log_msg(start_msg);

    if (g_screen_on && !g_in_aod_layer) {
        if (g_conf.app_switch && g_nrules > 0) {
            query_foreground_app(g_cur_app, sizeof(g_cur_app));
        }
        apply_target_mode(resolve_desired_target_id(), 0);
    } else if (g_screen_on && g_in_aod_layer) {
        if (!enter_aod_safe_mode("全屏 AOD", 0)) {
            g_in_aod_layer = 0;
            g_aod_entry_bright = -1;
            apply_target_mode(resolve_desired_target_id(), 1);
        }
        write_state();
    } else {
        enter_aod_safe_mode("息屏/Doze", 1);
        write_state();
    }

    int64_t boot_handoff_deadline = now_ms() + 15000;
    int did_second_handoff = 0;
    int64_t next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
    int64_t last_aod_wake_chk_ms = 0;
    g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            load_all_configs();
            g_wake_pending_verify = 0;
            g_downshift_pending_id = -1;
            g_downshift_since_ms = 0;
            if (g_screen_on && !g_in_aod_layer) {
                if (g_conf.app_switch && g_nrules > 0) {
                    query_foreground_app(g_cur_app, sizeof(g_cur_app));
                }
                apply_target_mode(resolve_desired_target_id(), 0);
            }
            next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
        }

        struct pollfd fds[2];
        int nfds = 0;
        int idx_disp = -1, idx_ino = -1;
        if (g_fd_disp >= 0) {
            idx_disp = nfds;
            fds[nfds].fd = g_fd_disp;
            fds[nfds].events = POLLIN | POLLPRI;
            fds[nfds].revents = 0;
            nfds++;
        }
        if (g_fd_inotify >= 0) {
            idx_ino = nfds;
            fds[nfds].fd = g_fd_inotify;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            nfds++;
        }

        /* Zero-poll when screen is OFF/Doze or no per-app rules are active!
         * During the brief (~5-8s) pre-Doze Fullscreen AOD window (g_in_aod_layer == 1),
         * cap timeout to 200ms as a fast fallback alongside kernel brightness/AOD events. */
        int want_app_poll = (g_screen_on && g_conf.app_switch && g_nrules > 0 &&
                             strcmp(g_conf.ltpo_mode, "keep") != 0);
        int timeout_ms = -1;
        if (want_app_poll) {
            int64_t rem = next_app_check_ms - now_ms();
            if (rem < 0) rem = 0;
            if (rem > 60000) rem = 60000;
            timeout_ms = (int)rem;
        }
        if (g_screen_on && g_in_aod_layer) {
            if (timeout_ms < 0 || timeout_ms > 200) timeout_ms = 200;
        }
        if (g_screen_on && !g_in_aod_layer && g_aod_pending_since_ms > 0) {
            int64_t rem = (g_aod_pending_since_ms + g_aod_delay_ms) - now_ms();
            if (rem < 0) rem = 0;
            if (timeout_ms < 0 || rem < timeout_ms) timeout_ms = (int)rem;
        }
        if (g_screen_on && !g_in_aod_layer && g_wake_pending_verify) {
            int64_t rem = g_wake_verify_deadline_ms - now_ms();
            if (rem < 0) rem = 0;
            if (timeout_ms < 0 || rem < timeout_ms) timeout_ms = (int)rem;
        }
        if (g_screen_on && !g_in_aod_layer && g_downshift_pending_id >= 0 && g_downshift_since_ms > 0) {
            int64_t rem = (g_downshift_since_ms + OC_DOWNSHIFT_DEBOUNCE_MS) - now_ms();
            if (rem < 0) rem = 0;
            if (timeout_ms < 0 || rem < timeout_ms) timeout_ms = (int)rem;
        }
        if (!did_second_handoff) {
            int64_t rem = boot_handoff_deadline - now_ms();
            int h_ms = (rem > 0) ? (int)rem : 1000;
            if (timeout_ms < 0 || h_ms < timeout_ms) timeout_ms = h_ms;
        }
        if (g_pending_power) timeout_ms = 0;

        int rc = poll(fds, (nfds_t)nfds, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            usleep(200000);
            continue;
        }

        if (!did_second_handoff && now_ms() >= boot_handoff_deadline) {
            did_second_handoff = 1;
            handoff_from_ltpo_tierd();
        }

        if (idx_ino >= 0 && (fds[idx_ino].revents & POLLIN)) {
            if (handle_inotify_events()) {
                next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
            }
        }

        if (g_pending_power || (idx_disp >= 0 && (fds[idx_disp].revents & (POLLIN | POLLPRI)))) {
            int ev_fps = -1, ev_power = 0, ev_power_val = -1, ev_bright = -1, ev_aod = -1;
            drain_disp_events(&ev_fps, &ev_power, &ev_power_val, &ev_bright, &ev_aod);

            if (ev_power) {
                if (ev_power_val >= 0) g_last_power_val = ev_power_val;
                int now_on;
                if (ev_power_val > 0) {
                    /* Explicit Doze / Doze_Suspend / Standby / Suspend / Off */
                    now_on = 0;
                } else {
                    /* Zero-delay wake check so OC pre-climb runs inside the dark ~150-330ms
                     * NOLP window (bl~233, BEFORE layer_has_aod:0 & BEFORE backlight ramp!). */
                    now_on = is_screen_awake(ev_power_val);
                    if (!now_on && !g_screen_on) {
                        usleep(10000);
                        now_on = is_screen_awake(ev_power_val);
                    }
                    if (!now_on && !g_screen_on) {
                        usleep(25000);
                        now_on = is_screen_awake(ev_power_val);
                    }
                    if (!now_on && !g_screen_on) {
                        usleep(50000);
                        now_on = is_screen_awake(ev_power_val);
                    }
                }
                if (now_on && !g_screen_on) {
                    g_screen_on = 1;
                    g_aod_pending_since_ms = 0;
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                    g_aod_entry_bright = -1;
                    g_drift_retries = 0;
                    g_downshift_pending_id = -1;
                    g_downshift_since_ms = 0;
                    g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                    int want = resolve_desired_target_id();
                    const rate_t *wrate = find_rate_by_id(want);
                    if (wrate && need_31117_lock(wrate)) {
                        /* Locked OC target (>120Hz): pre-climb 60/120->132->144 IMMEDIATELY inside
                         * the dark NOLP window (~186ms) BEFORE desktop renders or backlight ramps!
                         * Schedule +350ms mAwake verify so locked AOD pulses/failed FOD never hit LP1@144Hz. */
                        g_in_aod_layer = 0;
                        apply_target_mode(want, 1);
                        g_wake_pending_verify = 1;
                        g_wake_verify_deadline_ms = now_ms() + 350LL;
                        next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
                    } else {
                        /* Native <=120Hz target (31117=0): verify mAwake before unlocking 31117=60/120
                         * so AOD/FOD never triggers HyperOS 165Hz snapback. */
                        g_wake_pending_verify = 0;
                        char fg[160] = "";
                        int awake = -1;
                        query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
                        if (awake == 0) {
                            usleep(45000);
                            query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
                        }
                        g_in_aod_layer = (awake == 0) ? 1 : 0;
                        if (!g_in_aod_layer) {
                            if (fg[0]) {
                                strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                                g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                            }
                            want = resolve_desired_target_id();
                            if (want >= 0 || g_lock_fps != 0) {
                                apply_target_mode(want, 1);
                            } else {
                                sync_touch_rate(120, 1);
                            }
                        } else {
                            g_aod_entry_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                        }
                        next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
                    }
                } else if (!now_on) {
                    /* Stage 2 (real Doze/Doze_Suspend/Off): hold Stage 1's pre-LP1 60Hz (6d 01)
                     * with ZERO commands inside LP1/LP2, and enter poll(-1) sleep (0.00% CPU). */
                    g_screen_on = 0;
                    g_in_aod_layer = 0;
                    g_aod_pending_since_ms = 0;
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                    g_aod_entry_bright = -1;
                    g_wake_pending_verify = 0;
                    g_downshift_pending_id = -1;
                    g_downshift_since_ms = 0;
                    g_last_bright = -1;
                    enter_aod_safe_mode("息屏/Doze", 1);
                }
            } else {
                /* Instant kernel Fullscreen AOD status notifications (type 15) */
                if (ev_aod == 1 && g_screen_on && !g_in_aod_layer && g_aod_pending_since_ms == 0) {
                    g_aod_pending_since_ms = now_ms();
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                } else if (ev_aod == 0 && g_aod_pending_since_ms > 0) {
                    g_aod_pending_since_ms = 0;
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                }

                /* Instant backlight-dim lock detection: since MI_DISP_EVENT_FULLSCREEN_AOD does not
                 * always fire on lock, check mAwake on brightness drop (throttled 400ms) so the 3.0s
                 * Stage 1 timer starts at t~0.1s and always completes >2.5s BEFORE LP1 (~6.2s)! */
                if (ev_bright > 0 && g_screen_on && !g_in_aod_layer && g_aod_pending_since_ms == 0 &&
                    strcmp(g_conf.ltpo_mode, "keep") != 0 &&
                    g_last_bright > 0 && ev_bright < g_last_bright) {
                    int64_t tnow = now_ms();
                    if ((tnow - g_last_dim_chk_ms) >= 400) {
                        g_last_dim_chk_ms = tnow;
                        if (is_aod_sleep_active()) {
                            g_aod_pending_since_ms = tnow;
                            g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                            g_wake_pending_verify = 0;
                        }
                    }
                }
                if (ev_bright > 0) g_last_bright = ev_bright;

                /* Instant wake detection out of pre-Doze Fullscreen AOD via brightness ramp-up (event 5),
                 * AOD-off (event 15), or FPS change (event 4) -> <100ms response instead of 2s poll! */
                int wake_hint = (ev_aod == 0) || (ev_fps > 0) ||
                                (ev_bright > 0 && g_aod_entry_bright >= 0 && ev_bright > g_aod_entry_bright);
                if (g_screen_on && g_in_aod_layer && wake_hint) {
                    int64_t tnow = now_ms();
                    if ((tnow - last_aod_wake_chk_ms) >= 80) {
                        last_aod_wake_chk_ms = tnow;
                        char fg[160] = "";
                        int awake = -1;
                        query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
                        if (awake != 0) {
                            g_in_aod_layer = 0;
                            g_aod_pending_since_ms = 0;
                            g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                            g_aod_entry_bright = -1;
                            g_wake_pending_verify = 0;
                            g_downshift_pending_id = -1;
                            g_downshift_since_ms = 0;
                            g_drift_retries = 0;
                            g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                            if (fg[0]) {
                                strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                                g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                            }
                            int want = resolve_desired_target_id();
                            if (want >= 0 || g_lock_fps != 0) {
                                apply_target_mode(want, 1);
                            } else {
                                sync_touch_rate(120, 1);
                            }
                            next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
                        }
                    }
                } else if (ev_fps > 0) {
                    /* Self-heal g_screen_on only if last kernel power event was ON (never during Doze/AOD) */
                    if (!g_screen_on && g_last_power_val <= 0 && is_screen_awake(-1)) {
                        char fg[160] = "";
                        int awake = -1;
                        query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
                        int aod = (awake == 0) ? 1 : 0;
                        g_screen_on = 1;
                        g_in_aod_layer = aod;
                        g_aod_pending_since_ms = 0;
                        g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                        g_aod_entry_bright = aod ? read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH) : -1;
                        g_wake_pending_verify = 0;
                        g_downshift_pending_id = -1;
                        g_downshift_since_ms = 0;
                        g_drift_retries = 0;
                        g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                        if (!aod) {
                            if (fg[0]) {
                                strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                                g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                            }
                            int want = resolve_desired_target_id();
                            if (want >= 0 || g_lock_fps != 0) {
                                apply_target_mode(want, 1);
                            }
                        }
                        next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
                    } else if (g_screen_on && !g_in_aod_layer && g_target_id >= 0 &&
                               strcmp(g_conf.ltpo_mode, "keep") != 0) {
                        const rate_t *tgt = find_rate_by_id(g_target_id);
                        int64_t tnow = now_ms();
                        if (tgt) {
                            int locked = need_31117_lock(tgt);
                            int drifted = locked ? (ev_fps != tgt->fps) : (ev_fps > tgt->fps);
                            if (!drifted) {
                                g_drift_retries = 0;
                            } else if ((tnow - g_last_drift_fix_ms) >= 1500) {
                                if (is_aod_sleep_active()) {
                                    /* Device entered Fullscreen AOD fade-out (mAwake=false):
                                     * start 3.0s debounce so short lock/unlock stays on 144Hz! */
                                    if (g_aod_pending_since_ms == 0) {
                                        g_aod_pending_since_ms = tnow;
                                        g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                                    }
                                } else if (g_aod_pending_since_ms == 0 && g_drift_retries < 3) {
                                    g_drift_retries++;
                                    g_last_drift_fix_ms = tnow;
                                    if (locked) {
                                        /* Locked tier drifted unexpectedly: restore cleanly */
                                        apply_target_mode(tgt->id, 1);
                                    } else {
                                        /* Native tier exceeded ceiling (e.g. 60Hz jumped to 120Hz): re-cap */
                                        set_system_peak_bounds(tgt->fps);
                                        sf_call_1035(tgt->id);
                                        usleep(30000);
                                        drain_disp_events(NULL, NULL, NULL, NULL, NULL);
                                    }
                                } else if (g_aod_pending_since_ms == 0 && g_drift_retries == 3) {
                                    g_drift_retries++;
                                    char dmsg[220];
                                    snprintf(dmsg, sizeof(dmsg),
                                             "目标 %dHz 连续重设未生效(当前 %dHz，可能受温控或超频未加载影响)，已暂停自动重试直至切档或亮屏",
                                             tgt->fps, ev_fps);
                                    log_msg(dmsg);
                                }
                            }
                        }
                    }
                }
            }
        }

        /* Fast pre-Doze AOD wake fallback (200ms) even if brightness stayed equal on wake or app_switch==0 */
        if (g_screen_on && g_in_aod_layer && (now_ms() - last_aod_wake_chk_ms) >= 180) {
            last_aod_wake_chk_ms = now_ms();
            char fg[160] = "";
            int awake = -1;
            query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
            if (awake != 0) {
                g_in_aod_layer = 0;
                g_aod_pending_since_ms = 0;
                g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                g_aod_entry_bright = -1;
                g_wake_pending_verify = 0;
                g_downshift_pending_id = -1;
                g_downshift_since_ms = 0;
                g_drift_retries = 0;
                g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                usleep(15000);
                if (fg[0]) {
                    strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                    g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                }
                int want = resolve_desired_target_id();
                if (want >= 0 || g_lock_fps != 0) {
                    apply_target_mode(want, 1);
                } else {
                    sync_touch_rate(120, 1);
                }
                next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
            }
        }

        /* Post-NOLP +350ms mAwake verification (works even when app_switch==0 / rules==0):
         * Distinguishes real unlock/lockscreen wake from locked AOD pulse / failed FOD so brief
         * locked pulses safely return to 60Hz at ~1.15s instead of slamming into LP1 at 144Hz! */
        if (g_screen_on && !g_in_aod_layer && g_wake_pending_verify &&
            now_ms() >= g_wake_verify_deadline_ms) {
            g_wake_pending_verify = 0;
            char fg[160] = "";
            int awake = -1;
            query_window_state((g_conf.app_switch && g_nrules > 0) ? fg : NULL, sizeof(fg), &awake);
            if (awake == 0) {
                if (g_aod_pending_since_ms == 0) {
                    g_aod_pending_since_ms = now_ms();
                    g_aod_delay_ms = AOD_PULSE_DELAY_MS;
                }
            } else {
                g_aod_pending_since_ms = 0;
                g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                if (fg[0] && strcmp(fg, g_cur_app) != 0) {
                    strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                    g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                    int want = resolve_desired_target_id();
                    if (want != g_target_id) {
                        apply_target_mode(want, 0);
                    } else {
                        write_state();
                    }
                }
            }
            next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
        }

        /* Confirm deferred Fullscreen AOD descent after g_aod_delay_ms (3.0s normal / 0.8s pulse),
         * completing cleanly >2.5s BEFORE LP1 (~6.2s) while keeping quick 1-3s lock/unlock on 144Hz! */
        if (g_screen_on && !g_in_aod_layer && g_aod_pending_since_ms > 0 &&
            now_ms() >= (g_aod_pending_since_ms + g_aod_delay_ms)) {
            g_aod_pending_since_ms = 0;
            g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
            if (is_aod_sleep_active()) {
                if (enter_aod_safe_mode("全屏 AOD", 0)) {
                    g_in_aod_layer = 1;
                    last_aod_wake_chk_ms = now_ms();
                } else {
                    /* User woke/unlocked mid-descent: immediately climb back to target OC! */
                    g_in_aod_layer = 0;
                    g_aod_entry_bright = -1;
                    g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                    usleep(15000);
                    int want = resolve_desired_target_id();
                    if (want >= 0 || g_lock_fps != 0) {
                        apply_target_mode(want, 1);
                    }
                }
            }
            next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
        }

        /* Periodic foreground app & WindowManager mAwake check + 3.5s OC exit downshift debounce:
         * - Upshifting (e.g. 144->165 entering game) is ALWAYS instant.
         * - Downshifting out of OC (e.g. 165->144 / 144->120) requires 3.5s stable non-high-FPS
         *   foreground so brief shade/recents swipes & landscape->portrait exit rotations NEVER
         *   trigger mid-animation switches or 165->144->165 ping-pong! */
        int64_t loop_now = now_ms();
        int downshift_due = (g_downshift_pending_id >= 0 && g_downshift_since_ms > 0 &&
                             loop_now >= (g_downshift_since_ms + OC_DOWNSHIFT_DEBOUNCE_MS));
        if (g_screen_on && !g_in_aod_layer && g_conf.app_switch && g_nrules > 0 &&
            strcmp(g_conf.ltpo_mode, "keep") != 0 &&
            (loop_now >= next_app_check_ms || downshift_due)) {
            char fg[160] = "";
            int awake = -1;
            query_window_state(fg, sizeof(fg), &awake);
            int aod_now = (awake == 0) ? 1 : 0;
            if (aod_now) {
                g_downshift_pending_id = -1;
                g_downshift_since_ms = 0;
                if (g_aod_pending_since_ms == 0) {
                    g_aod_pending_since_ms = now_ms();
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                } else if (now_ms() >= (g_aod_pending_since_ms + g_aod_delay_ms)) {
                    g_aod_pending_since_ms = 0;
                    g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                    if (enter_aod_safe_mode("全屏 AOD", 0)) {
                        g_in_aod_layer = 1;
                        last_aod_wake_chk_ms = now_ms();
                    } else {
                        g_in_aod_layer = 0;
                        g_aod_entry_bright = -1;
                        g_last_bright = read_sysfs_int(&g_fd_bright, BRIGHTNESS_PATH);
                        usleep(15000);
                        int want = resolve_desired_target_id();
                        if (want >= 0 || g_lock_fps != 0) {
                            apply_target_mode(want, 1);
                        }
                    }
                }
            } else {
                g_aod_pending_since_ms = 0;
                g_aod_delay_ms = AOD_NORMAL_DELAY_MS;
                int app_changed = (fg[0] && strcmp(fg, g_cur_app) != 0);
                if (app_changed) {
                    strncpy(g_cur_app, fg, sizeof(g_cur_app) - 1);
                    g_cur_app[sizeof(g_cur_app) - 1] = '\0';
                }
                int want = resolve_desired_target_id();
                if (want == g_target_id) {
                    g_downshift_pending_id = -1;
                    g_downshift_since_ms = 0;
                    if (app_changed) write_state();
                } else {
                    const rate_t *cur_r = find_rate_by_id(g_target_id);
                    const rate_t *want_r = find_rate_by_id(want);
                    int is_oc_downshift = (cur_r && (cur_r->is_oc || cur_r->fps > 120) &&
                                           want_r && want_r->fps < cur_r->fps);
                    if (!is_oc_downshift) {
                        g_downshift_pending_id = -1;
                        g_downshift_since_ms = 0;
                        apply_target_mode(want, 0);
                    } else {
                        int64_t tnow = now_ms();
                        if (g_downshift_pending_id != want || g_downshift_since_ms == 0) {
                            g_downshift_pending_id = want;
                            g_downshift_since_ms = tnow;
                            if (app_changed) write_state();
                        } else if (tnow >= (g_downshift_since_ms + OC_DOWNSHIFT_DEBOUNCE_MS)) {
                            g_downshift_pending_id = -1;
                            g_downshift_since_ms = 0;
                            apply_target_mode(want, 0);
                        }
                    }
                }
            }
            next_app_check_ms = now_ms() + (int64_t)g_conf.app_interval * 1000LL;
        }
    }

    log_msg("haotian_astra_d 已停止");
    if (g_fd_inotify >= 0) close(g_fd_inotify);
    if (g_fd_disp >= 0) close(g_fd_disp);
    if (g_fd_touch >= 0) close(g_fd_touch);
    if (g_fd_dyn_fps >= 0) close(g_fd_dyn_fps);
    if (g_fd_bright >= 0) close(g_fd_bright);
    if (g_fd_doze >= 0) close(g_fd_doze);
    return 0;
}
