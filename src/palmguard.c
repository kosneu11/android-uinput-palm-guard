#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_SLOTS 16
#define MAX_PENDING_KEYS 16
#define MAX_LOG_BYTES (200 * 1024)
#define VIRT_DEV_NAME "touchpanel_palm"

#ifndef MT_TOOL_FINGER
#define MT_TOOL_FINGER 0
#endif
#ifndef MT_TOOL_PALM
#define MT_TOOL_PALM 2
#endif

enum slot_state {
    ST_IDLE = 0,
    ST_ACTIVE,
    ST_EDGE_CAND,
    ST_SUPPRESSED
};

struct slot_info {
    bool phys_active;
    int phys_id;
    int x, y;
    int down_x, down_y;
    int major, minor, width, pressure;
    long long down_ms;

    enum slot_state state;
    bool virt_down;
    int virt_id;

    bool just_down;
    bool just_up;
    bool close_prev_virt;
    bool dirty_x, dirty_y;
    bool dirty_maj, dirty_min, dirty_wid, dirty_prs;
};

struct config {
    int enabled;
    int edge_zone_px;
    int narrow_edge_px;
    int commit_margin_px;
    int kb_y_min_px;
    int kb_edge_inner_px;
    int kb_max_hold_ms;
    int palm_major_thd;
    int palm_width_thd;
    int debug;
};

struct key_ev {
    int code;
    int value;
};

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t reload_requested;

static const char *phys_name = "touchpanel";
static const char *config_path = "/data/adb/modules/palmguard/config";
static const char *log_path = NULL;
static FILE *log_fp = NULL;
static int log_writes_since_check = 0;

static int touch_fd = -1;
static int uinput_fd = -1;
static int virt_ro_fd = -1;
static bool touch_grabbed = false;
static bool activity_since_idle = false;

static int max_x = 12640;
static int max_y = 27800;
static int scale_x = 10;
static int scale_y = 10;
static int num_slots = 10;

static struct config cfg;
static struct slot_info slots[MAX_SLOTS];
static int cur_phys_slot = 0;
static bool cur_phys_slot_valid = true;
static int last_virt_slot = -1;
static bool virt_btn_touch = false;
static int next_virt_id = 1;

static struct key_ev pending_keys[MAX_PENDING_KEYS];
static int pending_key_count = 0;

static struct input_event out_buf[12 * MAX_SLOTS + 32];
static int out_count = 0;

/* Optional capture hook for --self-test (zero overhead in normal mode) */
static bool test_capture_mode = false;
static struct input_event test_captured[512];
static int test_captured_count = 0;

static void on_stop(int signo) {
    (void)signo;
    stop_requested = 1;
}

static void on_reload(int signo) {
    (void)signo;
    reload_requested = 1;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void open_log_if_needed(void) {
    if (!log_path) {
        log_fp = stderr;
        return;
    }
    if (log_fp && log_fp != stderr) {
        if (++log_writes_since_check >= 64) {
            log_writes_since_check = 0;
            struct stat st;
            if (fstat(fileno(log_fp), &st) == 0 && st.st_size > MAX_LOG_BYTES) {
                fclose(log_fp);
                log_fp = NULL;
                char old_path[512];
                snprintf(old_path, sizeof(old_path), "%s.old", log_path);
                rename(log_path, old_path);
            }
        }
    }
    if (!log_fp) {
        log_fp = fopen(log_path, "a");
        if (!log_fp) log_fp = stderr;
    }
}

static void note(const char *fmt, ...) {
    open_log_if_needed();
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
    fprintf(log_fp, "%s ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(log_fp, fmt, ap);
    va_end(ap);
    fputc('\n', log_fp);
    fflush(log_fp);
}

static void default_config(void) {
    cfg.enabled = 1;
    cfg.edge_zone_px = 110;
    cfg.narrow_edge_px = 65;
    cfg.commit_margin_px = 20;
    cfg.kb_y_min_px = 1850;
    cfg.kb_edge_inner_px = 35;
    cfg.kb_max_hold_ms = 120;
    cfg.palm_major_thd = 28;
    cfg.palm_width_thd = 28;
    cfg.debug = 0;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void load_config(void) {
    default_config();
    if (!config_path) return;
    FILE *f = fopen(config_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *v = eq + 1;
        /* trim trailing spaces on key */
        char *ke = eq - 1;
        while (ke >= k && (*ke == ' ' || *ke == '\t')) *ke-- = '\0';
        int val = atoi(v);
        if (strcmp(k, "enabled") == 0) cfg.enabled = val ? 1 : 0;
        else if (strcmp(k, "edge_zone_px") == 0) cfg.edge_zone_px = clamp_int(val, 20, 300);
        else if (strcmp(k, "narrow_edge_px") == 0) cfg.narrow_edge_px = clamp_int(val, 0, 200);
        else if (strcmp(k, "commit_margin_px") == 0) cfg.commit_margin_px = clamp_int(val, 5, 150);
        else if (strcmp(k, "kb_y_min_px") == 0) cfg.kb_y_min_px = clamp_int(val, 0, 4000);
        else if (strcmp(k, "kb_edge_inner_px") == 0) cfg.kb_edge_inner_px = clamp_int(val, 0, 150);
        else if (strcmp(k, "kb_max_hold_ms") == 0) cfg.kb_max_hold_ms = clamp_int(val, 0, 1000);
        else if (strcmp(k, "palm_major_thd") == 0) cfg.palm_major_thd = clamp_int(val, 10, 255);
        else if (strcmp(k, "palm_width_thd") == 0) cfg.palm_width_thd = clamp_int(val, 10, 255);
        else if (strcmp(k, "debug") == 0) cfg.debug = val ? 1 : 0;
    }
    fclose(f);
    note("config loaded: enabled=%d edge=%dpx narrow=%dpx commit=%dpx kb_y=%dpx kb_inner=%dpx kb_ms=%d major=%d width=%d debug=%d",
         cfg.enabled, cfg.edge_zone_px, cfg.narrow_edge_px, cfg.commit_margin_px,
         cfg.kb_y_min_px, cfg.kb_edge_inner_px, cfg.kb_max_hold_ms,
         cfg.palm_major_thd, cfg.palm_width_thd, cfg.debug);
}

static bool test_bit(const unsigned char *bits, int bit) {
    return (bits[bit / 8] & (1 << (bit % 8))) != 0;
}

static int open_input_named_ex(const char *wanted, bool quiet, char *out_path, size_t out_path_sz) {
    for (int i = 0; i < 64; ++i) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char name[256] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 && strcmp(name, wanted) == 0) {
            if (out_path && out_path_sz > 0) {
                snprintf(out_path, out_path_sz, "%s", path);
            }
            if (!quiet) {
                note("opened input %s (%s)", path, name);
            }
            return fd;
        }
        close(fd);
    }
    return -1;
}

static int open_input_named(const char *wanted) {
    return open_input_named_ex(wanted, false, NULL, 0);
}

static void silence_evdev_client_queue(int fd) {
#ifdef EVIOCSMASK
    /* Mute queued event delivery on virt_ro_fd so the kernel ring buffer never overflows
       with SYN_DROPPED at 120-240Hz; EVIOCGMTSLOTS still reads live kernel MT state. */
    unsigned char zeros[128];
    memset(zeros, 0, sizeof(zeros));
    const __u32 types[] = { EV_SYN, EV_KEY, EV_ABS };
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        struct input_mask m;
        memset(&m, 0, sizeof(m));
        m.type = types[i];
        m.codes_size = sizeof(zeros);
        m.codes_ptr = (uintptr_t)zeros;
        (void)ioctl(fd, EVIOCSMASK, &m);
    }
#else
    (void)fd;
#endif
}

static int open_virt_monitor_with_retry(void) {
    char path[64] = {0};
    for (int attempt = 0; attempt < 20 && !stop_requested; ++attempt) {
        int fd = open_input_named_ex(VIRT_DEV_NAME, true, path, sizeof(path));
        if (fd >= 0) {
            silence_evdev_client_queue(fd);
            note("opened virtual monitor %s (%s)", path, VIRT_DEV_NAME);
            return fd;
        }
        usleep(25000);
    }
    note("warning: could not open virtual monitor for '%s' (self-heal disabled)", VIRT_DEV_NAME);
    return -1;
}

static int create_uinput_clone(int src_fd) {
    int fd = open("/dev/uinput", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        note("open /dev/uinput failed: %s", strerror(errno));
        return -1;
    }

    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);

    /* Copy INPUT_PROP bits */
    unsigned char prop_bits[INPUT_PROP_MAX / 8 + 1];
    memset(prop_bits, 0, sizeof(prop_bits));
    if (ioctl(src_fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
        for (int p = 0; p < INPUT_PROP_CNT; ++p) {
            if (test_bit(prop_bits, p)) ioctl(fd, UI_SET_PROPBIT, p);
        }
    }
    ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    /* Copy KEY bits */
    unsigned char key_bits[KEY_MAX / 8 + 1];
    memset(key_bits, 0, sizeof(key_bits));
    if (ioctl(src_fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0) {
        for (int k = 0; k < KEY_CNT; ++k) {
            if (test_bit(key_bits, k)) ioctl(fd, UI_SET_KEYBIT, k);
        }
    }
    ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_FINGER);

    /* Copy ABS bits and absinfo */
    bool has_tool_type = false;
    unsigned char abs_bits[ABS_MAX / 8 + 1];
    memset(abs_bits, 0, sizeof(abs_bits));
    if (ioctl(src_fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
        for (int a = 0; a < ABS_CNT; ++a) {
            if (!test_bit(abs_bits, a)) continue;
            struct input_absinfo info;
            memset(&info, 0, sizeof(info));
            if (ioctl(src_fd, EVIOCGABS(a), &info) < 0) continue;
            if (a == ABS_MT_TOOL_TYPE) {
                has_tool_type = true;
                if (info.maximum < MT_TOOL_PALM) info.maximum = MT_TOOL_PALM;
            }
            if (a == ABS_MT_POSITION_X && info.maximum > 0) {
                max_x = info.maximum;
            } else if (a == ABS_MT_POSITION_Y && info.maximum > 0) {
                max_y = info.maximum;
            } else if (a == ABS_MT_SLOT && info.maximum > 0) {
                num_slots = info.maximum + 1;
                if (num_slots > MAX_SLOTS) num_slots = MAX_SLOTS;
            }
            ioctl(fd, UI_SET_ABSBIT, a);
            struct uinput_abs_setup setup;
            memset(&setup, 0, sizeof(setup));
            setup.code = a;
            setup.absinfo = info;
            ioctl(fd, UI_ABS_SETUP, &setup);
        }
    }
    if (!has_tool_type) {
        struct uinput_abs_setup setup;
        memset(&setup, 0, sizeof(setup));
        setup.code = ABS_MT_TOOL_TYPE;
        setup.absinfo.minimum = 0;
        setup.absinfo.maximum = MT_TOOL_PALM;
        ioctl(fd, UI_SET_ABSBIT, ABS_MT_TOOL_TYPE);
        ioctl(fd, UI_ABS_SETUP, &setup);
    }

    scale_x = (max_x >= 4000) ? 10 : 1;
    scale_y = (max_y >= 8000) ? 10 : 1;

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x18d1;
    usetup.id.product = 0x5047;
    usetup.id.version = 1;
    snprintf(usetup.name, sizeof(usetup.name), "%s", VIRT_DEV_NAME);

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        note("uinput create failed: %s", strerror(errno));
        close(fd);
        return -1;
    }

    note("created uinput '%s' (max_x=%d max_y=%d scale=%dx%d slots=%d)",
         VIRT_DEV_NAME, max_x, max_y, scale_x, scale_y, num_slots);
    return fd;
}

static void emit(int type, int code, int value) {
    /* Leave 1 slot reserved for trailing SYN_REPORT in flush_uinput() */
    int cap = (int)(sizeof(out_buf) / sizeof(out_buf[0]));
    if (out_count >= cap - 1) return;
    struct input_event *e = &out_buf[out_count++];
    memset(e, 0, sizeof(*e));
    e->type = type;
    e->code = code;
    e->value = value;
}

static void emit_slot(int s) {
    if (last_virt_slot != s) {
        emit(EV_ABS, ABS_MT_SLOT, s);
        last_virt_slot = s;
    }
}

static void flush_uinput(void) {
    if (out_count <= 0) return;
    struct input_event *syn = &out_buf[out_count++];
    memset(syn, 0, sizeof(*syn));
    syn->type = EV_SYN;
    syn->code = SYN_REPORT;
    syn->value = 0;
    if (test_capture_mode) {
        for (int i = 0; i < out_count && test_captured_count < (int)(sizeof(test_captured) / sizeof(test_captured[0])); ++i) {
            test_captured[test_captured_count++] = out_buf[i];
        }
        out_count = 0;
        last_virt_slot = -1;
        return;
    }
    const unsigned char *ptr = (const unsigned char *)out_buf;
    size_t remaining = (size_t)out_count * sizeof(out_buf[0]);
    while (remaining > 0) {
        ssize_t w = write(uinput_fd, ptr, remaining);
        if (w < 0) {
            if (errno == EINTR) continue;
            note("uinput write error (%zu remaining): %s", remaining, strerror(errno));
            break;
        }
        if (w == 0) {
            note("uinput write returned 0 (%zu remaining)", remaining);
            break;
        }
        ptr += (size_t)w;
        remaining -= (size_t)w;
    }
    out_count = 0;
    /* Always re-emit ABS_MT_SLOT on the next frame to prevent slot desync with kernel */
    last_virt_slot = -1;
}

static int alloc_virt_id(void) {
    int id = next_virt_id++;
    if (next_virt_id > 60000) next_virt_id = 1;
    return id;
}

static bool is_touch_key(int code) {
    return code == BTN_TOUCH || code == BTN_TOOL_FINGER ||
           code == BTN_TOOL_DOUBLETAP || code == BTN_TOOL_TRIPLETAP ||
           code == BTN_TOOL_QUADTAP || code == BTN_TOOL_QUINTTAP;
}

static bool in_edge_x(int x) {
    int ez = cfg.edge_zone_px * scale_x;
    return x <= ez || x >= max_x - ez;
}

static bool in_narrow_edge_x(int x) {
    int nz = cfg.narrow_edge_px * scale_x;
    return nz > 0 && (x <= nz || x >= max_x - nz);
}

static bool past_commit_x(int x) {
    int lim = (cfg.edge_zone_px + cfg.commit_margin_px) * scale_x;
    return x > lim && x < max_x - lim;
}

static bool is_large_palm(const struct slot_info *sl) {
    return in_edge_x(sl->x) &&
           (sl->major >= cfg.palm_major_thd || sl->width >= cfg.palm_width_thd);
}

static int count_virt_down(void) {
    int c = 0;
    for (int i = 0; i < num_slots; ++i) {
        if (slots[i].virt_down) c++;
    }
    return c;
}

static bool has_active_center_slot(void) {
    for (int i = 0; i < num_slots; ++i) {
        if (slots[i].phys_active && slots[i].state == ST_ACTIVE && !slots[i].just_down) {
            return true;
        }
    }
    return false;
}

static bool has_active_keyboard_center_slot(void) {
    int kb_y = cfg.kb_y_min_px * scale_y;
    for (int i = 0; i < num_slots; ++i) {
        if (slots[i].phys_active && slots[i].state == ST_ACTIVE && !slots[i].just_down &&
            slots[i].y >= kb_y) {
            return true;
        }
    }
    return false;
}

static bool has_any_phys_active(void) {
    for (int i = 0; i < num_slots; ++i) {
        if (slots[i].phys_active) return true;
    }
    return false;
}

static bool read_mt_slots_from_fd(int fd, int code, int *vals, int count) {
    if (fd < 0 || count <= 0 || count > MAX_SLOTS) return false;
    struct {
        __u32 code;
        __s32 values[MAX_SLOTS];
    } req;
    memset(&req, 0, sizeof(req));
    req.code = (unsigned int)code;
    if (ioctl(fd, EVIOCGMTSLOTS(sizeof(__u32) + (size_t)count * sizeof(__s32)), &req) < 0) {
        return false;
    }
    for (int i = 0; i < count; ++i) vals[i] = req.values[i];
    return true;
}

static bool read_kernel_mt_slots(int code, int *vals, int count) {
    return read_mt_slots_from_fd(touch_fd, code, vals, count);
}

static int reconcile_virtual_tids(const char *reason, const int *tids) {
    if (!tids) return 0;
    if (count_virt_down() > 0 || virt_btn_touch) return 0;

    int leaked = 0;
    for (int i = 0; i < num_slots; ++i) {
        if (tids[i] >= 0) {
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            note("self-heal (%s): closed leaked kernel slot %d (tid=%d)", reason, i, tids[i]);
            leaked++;
        }
    }
    if (leaked > 0) {
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_KEY, BTN_TOOL_FINGER, 0);
        flush_uinput();
    }
    return leaked;
}

static void reconcile_virtual_slots(const char *reason) {
    if (test_capture_mode || virt_ro_fd < 0) return;
    if (count_virt_down() > 0 || virt_btn_touch) return;

    int tids[MAX_SLOTS];
    if (!read_mt_slots_from_fd(virt_ro_fd, ABS_MT_TRACKING_ID, tids, num_slots)) return;
    (void)reconcile_virtual_tids(reason, tids);
}

static void sync_axes_from_kernel(void) {
    if (touch_fd < 0) return;
    int vals[MAX_SLOTS];
    if (read_kernel_mt_slots(ABS_MT_POSITION_X, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].x = vals[i];
    }
    if (read_kernel_mt_slots(ABS_MT_POSITION_Y, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].y = vals[i];
    }
    if (read_kernel_mt_slots(ABS_MT_TOUCH_MAJOR, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].major = vals[i];
    }
    if (read_kernel_mt_slots(ABS_MT_TOUCH_MINOR, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].minor = vals[i];
    }
    if (read_kernel_mt_slots(ABS_MT_WIDTH_MAJOR, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].width = vals[i];
    }
    if (read_kernel_mt_slots(ABS_MT_PRESSURE, vals, num_slots)) {
        for (int i = 0; i < num_slots; ++i) slots[i].pressure = vals[i];
    }
    struct input_absinfo abs_slot;
    memset(&abs_slot, 0, sizeof(abs_slot));
    if (ioctl(touch_fd, EVIOCGABS(ABS_MT_SLOT), &abs_slot) == 0 &&
        abs_slot.value >= 0 && abs_slot.value < num_slots) {
        cur_phys_slot = abs_slot.value;
    } else {
        cur_phys_slot = 0;
    }
    cur_phys_slot_valid = true;
}

static void cancel_slots_as_palm(unsigned int mask) {
    if (!mask) return;
    /* Frame 1: mark canceled slots as MT_TOOL_PALM so Android emits ACTION_CANCEL */
    bool any_virt = false;
    for (int i = 0; i < num_slots; ++i) {
        if (!(mask & (1u << i))) continue;
        if (slots[i].virt_down) {
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM);
            any_virt = true;
        }
    }
    if (any_virt) flush_uinput();

    /* Frame 2: lift those slots and restore MT_TOOL_FINGER */
    for (int i = 0; i < num_slots; ++i) {
        if (!(mask & (1u << i))) continue;
        if (slots[i].virt_down) {
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            slots[i].virt_down = false;
        }
        slots[i].state = ST_SUPPRESSED;
    }
    bool went_up = false;
    if (virt_btn_touch && count_virt_down() == 0) {
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_KEY, BTN_TOOL_FINGER, 0);
        virt_btn_touch = false;
        went_up = true;
    }
    if (out_count > 0) flush_uinput();
    if (went_up) reconcile_virtual_slots("palm_cancel_up");
}

static void release_all_virtual_slots(bool as_palm, const char *reconcile_reason) {
    unsigned int mask = 0;
    for (int i = 0; i < num_slots; ++i) {
        if (slots[i].virt_down) mask |= (1u << i);
    }
    bool reconciled = false;
    if (as_palm && mask) {
        cancel_slots_as_palm(mask);
        reconciled = true;
    } else if (mask) {
        for (int i = 0; i < num_slots; ++i) {
            if (!(mask & (1u << i))) continue;
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            slots[i].virt_down = false;
        }
        if (virt_btn_touch) {
            emit(EV_KEY, BTN_TOUCH, 0);
            emit(EV_KEY, BTN_TOOL_FINGER, 0);
            virt_btn_touch = false;
        }
        flush_uinput();
    }
    /* Always clear lingering virt_btn_touch even if mask == 0 */
    if (virt_btn_touch) {
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_KEY, BTN_TOOL_FINGER, 0);
        virt_btn_touch = false;
        flush_uinput();
    }
    memset(slots, 0, sizeof(slots));
    last_virt_slot = -1;
    if (reconcile_reason && !reconciled) {
        reconcile_virtual_slots(reconcile_reason);
    }
}

static void resync_after_dropped(void) {
    note("SYN_DROPPED: resetting virtual touch state");
    release_all_virtual_slots(true, "syn_dropped");
    pending_key_count = 0;
    sync_axes_from_kernel();
}

static bool is_keyboard_two_hand_tap(const struct slot_info *edge_sl, int center_y, long long now) {
    int kb_y = cfg.kb_y_min_px * scale_y;
    int kb_inner = cfg.kb_edge_inner_px * scale_x;
    if (center_y < kb_y || edge_sl->y < kb_y) return false;
    if (edge_sl->x <= kb_inner || edge_sl->x >= max_x - kb_inner) return false;
    if (now - edge_sl->down_ms >= cfg.kb_max_hold_ms) return false;
    return true;
}

static void process_frame(void) {
    long long now = now_ms();

    /* 1. Handle lifts and reused slots (close previous virtual contact before any new down) */
    for (int i = 0; i < num_slots; ++i) {
        struct slot_info *sl = &slots[i];
        if (sl->close_prev_virt) {
            if (sl->virt_down) {
                emit_slot(i);
                emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
                sl->virt_down = false;
            }
            sl->close_prev_virt = false;
            if (!sl->just_down) {
                sl->state = ST_IDLE;
            }
        }
        if (!sl->just_up) continue;
        if (sl->virt_down) {
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
            sl->virt_down = false;
        }
        sl->phys_active = false;
        sl->state = ST_IDLE;
        sl->just_up = false;
        sl->just_down = false;
        sl->dirty_x = sl->dirty_y = sl->dirty_maj = sl->dirty_min = sl->dirty_wid = sl->dirty_prs = false;
    }

    /* Flush lifts if any pending before we potentially cancel/open new slots?
       Wait: if a slot lifted in the same frame a new one went down, keeping lifts
       in out_buf until flush or flushing now avoids mixing with cancel frames. */
    if (out_count > 0) {
        bool went_up = false;
        if (virt_btn_touch && count_virt_down() == 0) {
            emit(EV_KEY, BTN_TOUCH, 0);
            emit(EV_KEY, BTN_TOOL_FINGER, 0);
            virt_btn_touch = false;
            went_up = true;
        }
        flush_uinput();
        if (went_up) reconcile_virtual_slots("lift_up");
    }

    /* 2. Classify new downs and update existing edge candidates */
    bool new_center_down = false;
    int new_center_x = 0;
    int new_center_y = 0;
    bool already_active_center = has_active_center_slot();
    unsigned int cancel_mask = 0;

    for (int i = 0; i < num_slots; ++i) {
        struct slot_info *sl = &slots[i];
        if (!sl->phys_active) continue;

        if (sl->just_down) {
            sl->down_x = sl->x;
            sl->down_y = sl->y;
            sl->down_ms = now;

            if (!cfg.enabled) {
                sl->state = ST_ACTIVE;
            } else if (is_large_palm(sl)) {
                sl->state = ST_SUPPRESSED;
                note("suppress large palm slot %d (x=%d y=%d maj=%d wid=%d)",
                     i, sl->x / scale_x, sl->y / scale_y, sl->major, sl->width);
            } else if (already_active_center && in_narrow_edge_x(sl->x)) {
                int kb_y = cfg.kb_y_min_px * scale_y;
                int kb_inner = cfg.kb_edge_inner_px * scale_x;
                bool kb_edge_key = (sl->y >= kb_y) &&
                                   (sl->x > kb_inner && sl->x < max_x - kb_inner) &&
                                   has_active_keyboard_center_slot();
                if (kb_edge_key) {
                    sl->state = ST_EDGE_CAND;
                    if (cfg.debug) {
                        note("allow kb edge key slot %d while center kb active (x=%d y=%d)",
                             i, sl->x / scale_x, sl->y / scale_y);
                    }
                } else {
                    sl->state = ST_SUPPRESSED;
                    note("suppress edge slot %d while center active (x=%d y=%d)",
                         i, sl->x / scale_x, sl->y / scale_y);
                }
            } else if (in_edge_x(sl->x)) {
                sl->state = ST_EDGE_CAND;
                if (cfg.debug) {
                    note("edge cand slot %d down (x=%d y=%d)", i, sl->x / scale_x, sl->y / scale_y);
                }
            } else {
                sl->state = ST_ACTIVE;
                new_center_down = true;
                new_center_x = sl->x;
                new_center_y = sl->y;
            }
        } else if (cfg.enabled && sl->state == ST_EDGE_CAND) {
            if (past_commit_x(sl->x)) {
                sl->state = ST_ACTIVE;
                if (cfg.debug) {
                    note("edge cand slot %d committed -> active (x=%d)", i, sl->x / scale_x);
                }
            } else if (is_large_palm(sl)) {
                cancel_mask |= (1u << i);
                note("cancel expanded palm slot %d (x=%d y=%d maj=%d wid=%d)",
                     i, sl->x / scale_x, sl->y / scale_y, sl->major, sl->width);
            }
        }
    }

    /* 3. Rule 1: a new touch in the main screen area cancels all idle edge candidates */
    if (cfg.enabled && new_center_down) {
        int canceled_count = 0;
        for (int i = 0; i < num_slots; ++i) {
            struct slot_info *sl = &slots[i];
            if (!sl->phys_active || sl->state != ST_EDGE_CAND) continue;
            if (is_keyboard_two_hand_tap(sl, new_center_y, now)) {
                if (cfg.debug) {
                    note("keep kb edge slot %d (x=%d y=%d age=%lldms)",
                         i, sl->x / scale_x, sl->y / scale_y, now - sl->down_ms);
                }
                continue;
            }
            cancel_mask |= (1u << i);
            canceled_count++;
        }
        if (canceled_count > 0) {
            note("cancel %d edge slot(s) on center tap (x=%d y=%d)",
                 canceled_count, new_center_x / scale_x, new_center_y / scale_y);
        }
    }

    /* 4. Emit palm cancellation frames BEFORE the new center finger goes down */
    if (cancel_mask) {
        cancel_slots_as_palm(cancel_mask);
    }

    /* 5. Emit normal frame for non-suppressed active/edge slots and non-touch keys */
    for (int k = 0; k < pending_key_count; ++k) {
        emit(EV_KEY, pending_keys[k].code, pending_keys[k].value);
    }
    pending_key_count = 0;

    for (int i = 0; i < num_slots; ++i) {
        struct slot_info *sl = &slots[i];
        if (!sl->phys_active) continue;

        if (sl->state == ST_SUPPRESSED) {
            sl->just_down = false;
            sl->dirty_x = sl->dirty_y = sl->dirty_maj = sl->dirty_min = sl->dirty_wid = sl->dirty_prs = false;
            continue;
        }

        if (sl->just_down) {
            sl->virt_down = true;
            sl->virt_id = alloc_virt_id();
            emit_slot(i);
            emit(EV_ABS, ABS_MT_TRACKING_ID, sl->virt_id);
            emit(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER);
            emit(EV_ABS, ABS_MT_POSITION_X, sl->x);
            emit(EV_ABS, ABS_MT_POSITION_Y, sl->y);
            if (sl->dirty_maj) emit(EV_ABS, ABS_MT_TOUCH_MAJOR, sl->major);
            if (sl->dirty_min) emit(EV_ABS, ABS_MT_TOUCH_MINOR, sl->minor);
            if (sl->dirty_wid) emit(EV_ABS, ABS_MT_WIDTH_MAJOR, sl->width);
            if (sl->dirty_prs) emit(EV_ABS, ABS_MT_PRESSURE, sl->pressure);
            sl->just_down = false;
            sl->dirty_x = sl->dirty_y = sl->dirty_maj = sl->dirty_min = sl->dirty_wid = sl->dirty_prs = false;
        } else if (sl->virt_down) {
            if (sl->dirty_x || sl->dirty_y || sl->dirty_maj || sl->dirty_min || sl->dirty_wid || sl->dirty_prs) {
                emit_slot(i);
                if (sl->dirty_x) emit(EV_ABS, ABS_MT_POSITION_X, sl->x);
                if (sl->dirty_y) emit(EV_ABS, ABS_MT_POSITION_Y, sl->y);
                if (sl->dirty_maj) emit(EV_ABS, ABS_MT_TOUCH_MAJOR, sl->major);
                if (sl->dirty_min) emit(EV_ABS, ABS_MT_TOUCH_MINOR, sl->minor);
                if (sl->dirty_wid) emit(EV_ABS, ABS_MT_WIDTH_MAJOR, sl->width);
                if (sl->dirty_prs) emit(EV_ABS, ABS_MT_PRESSURE, sl->pressure);
                sl->dirty_x = sl->dirty_y = sl->dirty_maj = sl->dirty_min = sl->dirty_wid = sl->dirty_prs = false;
            }
        }
    }

    int vdown = count_virt_down();
    bool went_up = false;
    if (vdown > 0 && !virt_btn_touch) {
        emit(EV_KEY, BTN_TOUCH, 1);
        emit(EV_KEY, BTN_TOOL_FINGER, 1);
        virt_btn_touch = true;
    } else if (vdown == 0 && virt_btn_touch) {
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_KEY, BTN_TOOL_FINGER, 0);
        virt_btn_touch = false;
        went_up = true;
    }

    if (out_count > 0) flush_uinput();
    if (went_up) reconcile_virtual_slots("frame_up");
}

static void handle_event(const struct input_event *ev) {
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_MT_SLOT) {
            if (ev->value >= 0 && ev->value < num_slots) {
                cur_phys_slot = ev->value;
                cur_phys_slot_valid = true;
            } else {
                cur_phys_slot_valid = false;
            }
            return;
        }
        if (!cur_phys_slot_valid) return;
        struct slot_info *sl = &slots[cur_phys_slot];
        switch (ev->code) {
            case ABS_MT_TRACKING_ID:
                if (ev->value >= 0) {
                    if (sl->virt_down || sl->just_up) {
                        /* Slot reused without lift or lifted+reopened in the same frame */
                        sl->close_prev_virt = sl->virt_down;
                    }
                    sl->phys_active = true;
                    sl->phys_id = ev->value;
                    sl->just_down = true;
                    sl->just_up = false;
                } else {
                    if (sl->phys_active || sl->virt_down) {
                        sl->just_up = true;
                        sl->just_down = false;
                    }
                }
                break;
            case ABS_MT_POSITION_X:
                sl->x = ev->value;
                sl->dirty_x = true;
                break;
            case ABS_MT_POSITION_Y:
                sl->y = ev->value;
                sl->dirty_y = true;
                break;
            case ABS_MT_TOUCH_MAJOR:
                sl->major = ev->value;
                sl->dirty_maj = true;
                break;
            case ABS_MT_TOUCH_MINOR:
                sl->minor = ev->value;
                sl->dirty_min = true;
                break;
            case ABS_MT_WIDTH_MAJOR:
                sl->width = ev->value;
                sl->dirty_wid = true;
                break;
            case ABS_MT_PRESSURE:
                sl->pressure = ev->value;
                sl->dirty_prs = true;
                break;
            default:
                break;
        }
    } else if (ev->type == EV_KEY) {
        if (ev->code == BTN_TOUCH && ev->value == 0) {
            /* Safety net: if driver signaled all fingers up, lift any lingering active/virtual slot */
            for (int i = 0; i < num_slots; ++i) {
                if ((slots[i].phys_active || slots[i].virt_down) && !slots[i].just_down) {
                    slots[i].just_up = true;
                }
            }
        } else if (!is_touch_key(ev->code)) {
            if (pending_key_count < MAX_PENDING_KEYS) {
                pending_keys[pending_key_count].code = ev->code;
                pending_keys[pending_key_count].value = ev->value;
                pending_key_count++;
            }
        }
    } else if (ev->type == EV_SYN) {
        if (ev->code == SYN_DROPPED) {
            resync_after_dropped();
        } else if (ev->code == SYN_REPORT) {
            process_frame();
        }
    }
}

static bool grab_physical_with_retry(void) {
    for (int attempt = 0; attempt < 25 && !stop_requested; ++attempt) {
        if (ioctl(touch_fd, EVIOCGRAB, 1) == 0) {
            touch_grabbed = true;
            note("EVIOCGRAB acquired on %s", phys_name);
            return true;
        }
        if (errno != EBUSY) {
            note("EVIOCGRAB failed: %s", strerror(errno));
            return false;
        }
        usleep(200000);
    }
    note("EVIOCGRAB timed out (EBUSY)");
    return false;
}

static void feed_ev(int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    handle_event(&ev);
}

static void reset_test_state(void) {
    memset(slots, 0, sizeof(slots));
    cur_phys_slot = 0;
    cur_phys_slot_valid = true;
    last_virt_slot = -1;
    virt_btn_touch = false;
    next_virt_id = 1;
    pending_key_count = 0;
    out_count = 0;
    test_captured_count = 0;
    default_config();
    max_x = 12640;
    max_y = 27800;
    scale_x = 10;
    scale_y = 10;
    num_slots = 10;
}

static int count_captured_ev(int type, int code, int value) {
    int c = 0;
    for (int i = 0; i < test_captured_count; ++i) {
        if (test_captured[i].type == type && test_captured[i].code == code &&
            test_captured[i].value == value) c++;
    }
    return c;
}

static int run_self_test(void) {
    test_capture_mode = true;
    log_fp = stderr;
    int fails = 0;

    /* Test 1: 2 palm edge points (slot 0 at x=12600, slot 1 at x=11800) + 3rd center finger (slot 2 at x=5000, y=8000) */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 10);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12600);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 14000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 11);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 11800);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 15500);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0; /* inspect events produced when 3rd finger taps center */
    feed_ev(EV_ABS, ABS_MT_SLOT, 2);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 12);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 5000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 8000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM) != 2 ||
        count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 2 ||
        count_captured_ev(EV_KEY, BTN_TOUCH, 0) != 1 ||
        count_captured_ev(EV_KEY, BTN_TOUCH, 1) != 1 ||
        count_virt_down() != 1 || !slots[2].virt_down) {
        fprintf(stderr, "FAIL Test 1 (2 edge palms + center tap)\n");
        fails++;
    }

    /* Test 2: single edge swipe up along right edge -> no cancel, 0ms delay */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 20);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12620);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 16000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 12000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM) != 0 ||
        count_virt_down() != 1 || !slots[0].virt_down) {
        fprintf(stderr, "FAIL Test 2 (edge swipe up)\n");
        fails++;
    }

    /* Test 3: active center finger scrolling + accidental narrow edge touch -> edge suppressed */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 30);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 6000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 15000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 31);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12550);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 14500);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (test_captured_count != 0 || slots[1].virt_down || slots[1].state != ST_SUPPRESSED) {
        fprintf(stderr, "FAIL Test 3 (suppress edge while center active)\n");
        fails++;
    }

    /* Test 4: fast two-hand keyboard typing (x=700, y=22000 then x=7000, y=21000) -> NOT canceled */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 40);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 700);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 22000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 41);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 7000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 21000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM) != 0 ||
        count_virt_down() != 2) {
        fprintf(stderr, "FAIL Test 4 (keyboard two-hand tap)\n");
        fails++;
    }

    /* Test 5: large palm major on edge -> suppressed immediately */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 50);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12400);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 15000);
    feed_ev(EV_ABS, ABS_MT_WIDTH_MAJOR, 32);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (test_captured_count != 0 || slots[0].virt_down || slots[0].state != ST_SUPPRESSED) {
        fprintf(stderr, "FAIL Test 5 (large palm immediate suppress)\n");
        fails++;
    }

    /* Test 6: slot reused without lift -> previous virtual slot closed even if new contact is suppressed */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 60);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 5000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 10000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    /* Reused in-place as a large palm on edge */
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 61);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12500);
    feed_ev(EV_ABS, ABS_MT_WIDTH_MAJOR, 35);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 1 ||
        slots[0].virt_down || virt_btn_touch || slots[0].state != ST_SUPPRESSED) {
        fprintf(stderr, "FAIL Test 6 (slot reuse without lift -> no ghost finger)\n");
        fails++;
    }

    /* Test 7: MT Protocol B axis cache -> repeated contact with same WIDTH_MAJOR=32 without new axis event */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 70);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12400);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 14000);
    feed_ev(EV_ABS, ABS_MT_WIDTH_MAJOR, 32);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    /* Second touch in slot 0: kernel omits ABS_MT_WIDTH_MAJOR because it stayed 32 */
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 71);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12450);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (test_captured_count != 0 || slots[0].virt_down || slots[0].state != ST_SUPPRESSED) {
        fprintf(stderr, "FAIL Test 7 (MT Protocol B cached WIDTH_MAJOR)\n");
        fails++;
    }

    /* Test 8: two-hand keyboard typing in order center -> edge key (x=7000,y=21000 then x=550,y=22000) */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 80);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 7000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 21000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 81);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 550);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 22000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (!slots[1].virt_down || count_virt_down() != 2) {
        fprintf(stderr, "FAIL Test 8 (keyboard center -> edge key allowed)\n");
        fails++;
    }

    /* Test 9: lifting all 3 fingers after edge cancel + SYN_DROPPED leaves clean idle state */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 90);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12600);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 14000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 91);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 5000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 8000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    /* Lift both */
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_virt_down() != 0 || virt_btn_touch) {
        fprintf(stderr, "FAIL Test 9a (clean lift after cancel)\n");
        fails++;
    }
    /* Now active finger + SYN_DROPPED */
    feed_ev(EV_ABS, ABS_MT_SLOT, 0);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 92);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 5000);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 8000);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_SYN, SYN_DROPPED, 0);
    if (count_virt_down() != 0 || virt_btn_touch ||
        count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM) != 1 ||
        count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 1) {
        fprintf(stderr, "FAIL Test 9b (SYN_DROPPED clean reset)\n");
        fails++;
    }

    /* Test 10: explicit ABS_MT_SLOT emitted in every frame (including slot 9 palm cancel Frame 1 & Frame 2) */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 9);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 100);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12617);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 10053);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_ABS, ABS_MT_SLOT, 1);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 101);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 1186);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 12463);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_SLOT, 9) != 2 ||
        count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_PALM) != 1 ||
        count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 1 ||
        slots[9].virt_down || !slots[1].virt_down || count_virt_down() != 1) {
        fprintf(stderr, "FAIL Test 10 (explicit ABS_MT_SLOT on slot 9 palm cancel)\n");
        fails++;
    }

    /* Test 11: BTN_TOUCH=0 safety net closes lingering slot 9 even if physical TRACKING_ID=-1 was missed */
    reset_test_state();
    feed_ev(EV_ABS, ABS_MT_SLOT, 9);
    feed_ev(EV_ABS, ABS_MT_TRACKING_ID, 110);
    feed_ev(EV_ABS, ABS_MT_POSITION_X, 12617);
    feed_ev(EV_ABS, ABS_MT_POSITION_Y, 10053);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    test_captured_count = 0;
    feed_ev(EV_KEY, BTN_TOUCH, 0);
    feed_ev(EV_SYN, SYN_REPORT, 0);
    if (count_captured_ev(EV_ABS, ABS_MT_SLOT, 9) != 1 ||
        count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 1 ||
        count_captured_ev(EV_KEY, BTN_TOUCH, 0) != 1 ||
        count_virt_down() != 0 || virt_btn_touch) {
        fprintf(stderr, "FAIL Test 11 (BTN_TOUCH=0 safety net closes slot 9)\n");
        fails++;
    }

    /* Test 12: reconcile_virtual_tids closes leaked kernel slot 9 when daemon thinks all fingers are up */
    reset_test_state();
    {
        int fake_tids[MAX_SLOTS];
        for (int i = 0; i < MAX_SLOTS; ++i) fake_tids[i] = -1;
        fake_tids[9] = 7509;
        int healed = reconcile_virtual_tids("unit_test", fake_tids);
        if (healed != 1 ||
            count_captured_ev(EV_ABS, ABS_MT_SLOT, 9) != 1 ||
            count_captured_ev(EV_ABS, ABS_MT_TOOL_TYPE, MT_TOOL_FINGER) != 1 ||
            count_captured_ev(EV_ABS, ABS_MT_TRACKING_ID, -1) != 1 ||
            count_captured_ev(EV_KEY, BTN_TOUCH, 0) != 1 ||
            count_captured_ev(EV_KEY, BTN_TOOL_FINGER, 0) != 1) {
            fprintf(stderr, "FAIL Test 12 (reconcile_virtual_tids leaked slot 9)\n");
            fails++;
        }
    }

    /* Test 13: release_all_virtual_slots clears lingering virt_btn_touch even when count_virt_down() == 0 */
    reset_test_state();
    virt_btn_touch = true;
    release_all_virtual_slots(true, NULL);
    if (virt_btn_touch ||
        count_captured_ev(EV_KEY, BTN_TOUCH, 0) != 1 ||
        count_captured_ev(EV_KEY, BTN_TOOL_FINGER, 0) != 1) {
        fprintf(stderr, "FAIL Test 13 (release_all_virtual_slots with virt_btn_touch && mask==0)\n");
        fails++;
    }

    printf("self-test: %s (%d failures)\n", fails == 0 ? "PASS" : "FAIL", fails);
    return fails == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        } else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) {
            phys_name = argv[++i];
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--self-test] [--dev touchpanel] [--config path] [--log path]\n", argv[0]);
            return 2;
        }
    }

    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    signal(SIGHUP, on_reload);

    load_config();

    touch_fd = open_input_named(phys_name);
    if (touch_fd < 0) {
        note("cannot find input device '%s'", phys_name);
        return 1;
    }

    uinput_fd = create_uinput_clone(touch_fd);
    if (uinput_fd < 0) {
        close(touch_fd);
        return 1;
    }

    virt_ro_fd = open_virt_monitor_with_retry();

    if (!grab_physical_with_retry()) {
        if (virt_ro_fd >= 0) close(virt_ro_fd);
        ioctl(uinput_fd, UI_DEV_DESTROY);
        close(uinput_fd);
        close(touch_fd);
        return 1;
    }

    /* Sync initial slot and axis caches from kernel */
    sync_axes_from_kernel();

    note("palmguard running (pid=%d)", (int)getpid());

    struct input_event batch[64];
    while (!stop_requested) {
        if (reload_requested) {
            reload_requested = 0;
            load_config();
        }
        struct pollfd pfd = { .fd = touch_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            note("poll error: %s", strerror(errno));
            break;
        }
        if (pr == 0) {
            if (count_virt_down() > 0 || virt_btn_touch || has_any_phys_active()) {
                int phys_tids[MAX_SLOTS];
                if (read_mt_slots_from_fd(touch_fd, ABS_MT_TRACKING_ID, phys_tids, num_slots)) {
                    bool phys_any = false;
                    for (int i = 0; i < num_slots; ++i) {
                        if (phys_tids[i] >= 0) {
                            phys_any = true;
                            break;
                        }
                    }
                    if (!phys_any) {
                        note("idle watchdog: physical touchpanel empty while state active, resetting");
                        release_all_virtual_slots(true, "idle_watchdog");
                        sync_axes_from_kernel();
                        activity_since_idle = false;
                    }
                }
            } else if (activity_since_idle) {
                reconcile_virtual_slots("idle_check");
                activity_since_idle = false;
            }
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            note("touch fd closed/error (revents=0x%x)", pfd.revents);
            break;
        }
        if (pfd.revents & POLLIN) {
            ssize_t n = read(touch_fd, batch, sizeof(batch));
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                note("read error: %s", strerror(errno));
                break;
            }
            if (n == 0) break;
            activity_since_idle = true;
            int count = (int)(n / (ssize_t)sizeof(batch[0]));
            for (int i = 0; i < count; ++i) {
                handle_event(&batch[i]);
            }
        }
    }

    note("palmguard stopping");
    release_all_virtual_slots(false, NULL);
    if (touch_grabbed) {
        ioctl(touch_fd, EVIOCGRAB, 0);
        touch_grabbed = false;
    }
    if (virt_ro_fd >= 0) {
        close(virt_ro_fd);
        virt_ro_fd = -1;
    }
    ioctl(uinput_fd, UI_DEV_DESTROY);
    close(uinput_fd);
    close(touch_fd);
    if (log_fp && log_fp != stderr) fclose(log_fp);
    return 0;
}
