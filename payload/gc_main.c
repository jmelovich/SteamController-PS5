/* SPDX-License-Identifier: GPL-3.0-or-later
 * SteamController-PS5: one active Steam Controller 2026 USB-C/Puck session.
 * Legacy adapters remain inherited source; supported runtime identities are
 * restricted by steam_usb. Virtual devices are owned by the slot registry.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/select.h>
#include <stdatomic.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include <dev/usb/usb_endian.h>

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>
#endif

#include "shellui_pad.h"
#include "gc_types.h"
#include "usb_helpers.h"
#include "controller_nintendo.h"
#include "controller_xbox.h"
#include "controller_steam.h"
#include "controller_sc2.h"
#include "steam_usb.h"
#include "sc2_profile.h"
#include "sc2_feed.h"
#include "sc2_control.h"
#include "sc2_status.h"
#include "webui.h"
#include "sc2_haptics.h"
#include "sc2_menu.h"
#include "sc2_gyro.h"
#include "ds_handoff.h"
#include "bridge_probe.h"
#include "game_hooks.h"
#include "bridge/wireless_ds4.h"
#include "slot_registry.h"
#include "slot_lifecycle.h"
#include "usb_session.h"
#include "diag_once.h"
#include "runtime_control.h"
#include "runtime_instance.h"
#include "runtime_startup.h"
#include "runtime_remote_setting.h"
#include "credential_kernel.h"
#include "runtime_policy.h"
#include "runtime_features.h"
#include "private_file.h"
#include "hid_backend.h"
#include "power_session.h"
#include "user_session.h"
#include "diagnostics.h"
#include "vda_pending.h"
#include "vda_bind_policy.h"

/* ── Logging ──────────────────────────────────────────────────────────── */
#define LOG_DIR  "/data/ghostpad"
#define PID_PATH "/data/ghostpad/gc_main.pid"
#define LOG_MAX  480

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_log_fd = -1;
static runtime_policy_t g_runtime_policy;
static pthread_mutex_t g_feature_lock = PTHREAD_MUTEX_INITIALIZER;
static power_session_t g_power = POWER_SESSION_INIT;
static hid_backend_t g_hid = HID_BACKEND_INIT;
static pthread_mutex_t g_hid_lock = PTHREAD_MUTEX_INITIALIZER;
static int hid_open_adapter(void *c){(void)c;return open("/dev/hid",O_RDWR|O_CLOEXEC);}
static int hid_ioctl_adapter(int fd,unsigned long op,void *p,void *c){(void)c;return ioctl(fd,op,p);}
static int hid_close_adapter(int fd,void *c){(void)c;return close(fd);}
static int hid_authorize_user(int32_t user,void *context);
static const hid_ops_t g_hid_ops={hid_open_adapter,hid_ioctl_adapter,hid_close_adapter,hid_authorize_user};
extern int32_t scePadVirtualDeviceInsertData(int32_t,const void *);
static int submit_virtual(int32_t h,const ScePadData *p){
 if(!g_runtime_policy.enable_direct_hid)return scePadVirtualDeviceInsertData(h,p);
 pthread_mutex_lock(&g_hid_lock);int r=hid_backend_insert(&g_hid,&g_hid_ops,h,p,NULL);
 pthread_mutex_unlock(&g_hid_lock);return r;
}

static int g_pid_lock_fd = -1;
static storage_status_t g_log_open_status;

static void startup_klog_error(const char *stage, int error) {
    char line[256];
    runtime_startup_format_error(line, sizeof(line), stage, error);
#ifdef __PROSPERO__
    klog_printf("%s", line);
#else
    (void)fprintf(stderr, "%s", line);
#endif
}

static void startup_klog_storage(const char *stage,
                                 const storage_status_t *status) {
    char full_stage[112];
    snprintf(full_stage, sizeof(full_stage), "%s/%s",
             stage ? stage : "storage",
             status ? storage_stage_name(status->stage) : "unknown");
    startup_klog_error(full_stage, status ? status->error : EIO);
}

void ghostpad_status_log_reset(void) {
    pthread_mutex_lock(&g_log_lock);
    int result = 0;
    if (g_log_fd >= 0) {
        storage_failure(&g_log_open_status, STORAGE_LOG_ARGUMENT, EALREADY);
        result = -1;
    } else {
        int fd = runtime_log_open_after_lock(LOG_DIR, g_pid_lock_fd,
                                             "gc_status.log",
                                             "gc_status.log.prev",
                                             &g_log_open_status);
        if (fd < 0) result = -1;
        else g_log_fd = fd;
    }
    pthread_mutex_unlock(&g_log_lock);
    (void)result;
}

void ghostpad_status_log(const char *fmt, ...) {
    char buf[LOG_MAX]; va_list ap;
    va_start(ap, fmt); vsnprintf(buf, sizeof(buf)-1, fmt, ap); va_end(ap);
    buf[LOG_MAX-1] = '\0';
    diagnostics_sanitize_raw_log(buf,sizeof(buf),buf);
    struct timespec log_now;
    uint64_t log_ms=clock_gettime(CLOCK_MONOTONIC,&log_now)==0 ?
        (uint64_t)log_now.tv_sec*1000u+(uint64_t)log_now.tv_nsec/1000000u:0;
    diagnostics_log(buf,log_ms);
    klog_printf("%s", buf);
    int file_log_failed = 0;
    storage_status_t file_log_status;
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fd >= 0) {
        size_t n = strnlen(buf, sizeof(buf));
        if (runtime_log_write(g_log_fd, buf, n, &file_log_status) != 0 ||
            (n && buf[n-1] != '\n' &&
             runtime_log_write(g_log_fd, "\n", 1, &file_log_status) != 0)) {
            int failed_fd = g_log_fd;
            g_log_fd = -1;
            (void)close(failed_fd);
            file_log_failed = 1;
        }
    }
    pthread_mutex_unlock(&g_log_lock);
    if (file_log_failed) startup_klog_storage("logging", &file_log_status);
}
#define gp_log(...) ghostpad_status_log("[GC] " __VA_ARGS__)

/* ── SCE stubs ────────────────────────────────────────────────────────── */
extern int32_t sceUserServiceInitialize(void *params);
extern int32_t sceUserServiceGetInitialUser(int32_t *outUserId);
extern int32_t sceUserServiceGetForegroundUser(int32_t *outUserId);
extern int32_t sceUserServiceGetLoginUserIdList(int32_t users[4]);
extern int32_t scePadInit(void);
extern int32_t scePadGetHandle(int32_t user,int32_t type,int32_t index);
extern int32_t scePadReadState(int32_t handle,ScePadData *data);
extern int32_t scePadSetProcessPrivilege(int32_t privilege);
extern int32_t scePadVirtualDeviceAddDevice(void *param, int32_t deviceType);
extern int32_t scePadVirtualDeviceDeleteDevice(int32_t handle);
extern int32_t scePadVirtualDeviceInsertData(int32_t handle, const void *padData);
extern int32_t sceKernelSendNotificationRequest(int unk0, void *req, size_t size, int unk1);

#define VIRTUAL_DEVICE_TYPE_DUALSENSE 3

/* ── Multi-controller slots ───────────────────────────────────────────── */
#define MAX_SLOTS SLOT_REGISTRY_MAX_SLOTS

static slot_registry_t g_slots;
static credential_kernel_scope_t g_runtime_credentials =
    CREDENTIAL_KERNEL_SCOPE_INITIALIZER;
static gc_diag_once_t g_vdi_error_log = GC_DIAG_ONCE_INIT;
static gc_diag_once_t g_direct_hid_transient_log = GC_DIAG_ONCE_INIT;
static gc_diag_once_t g_notification_error_log = GC_DIAG_ONCE_INIT;
/* One global Add transaction. Owner authorizes LibrePad-style event correlation
 * for dev.5; this is explicitly weaker than a direct ABI receipt. */
static pthread_mutex_t g_vda_create_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    vda_pending_reader_t reader;
    slot_registry_token_t token;
    uint32_t logout_epoch;
    int active, cancelled;
} g_pending_vda;
#define VDA_ASYNC_HANDLE (-2)
static runtime_remote_setting_fn g_remote_setting_fn;
static int g_remote_setting_resolve_error;
static pthread_once_t g_remote_setting_once = PTHREAD_ONCE_INIT;
static gc_diag_once_t g_remote_setting_diag = GC_DIAG_ONCE_INIT;
static gc_diag_once_t g_remote_setting_dlclose_diag = GC_DIAG_ONCE_INIT;
/* Pre-Add refusal: no AddDevice was issued, so the registry must clear the
 * reservation instead of setting its lifetime ambiguity latch. */
#define VDA_CREATE_SKIPPED (-3)
/* Keep the owned virtual pad briefly across a controller sleep/re-enumeration
 * so a short loss does not look like an unplug to the console. */
#define SC2_LINK_GRACE_MS 3000u
static void *g_mbus_module;
typedef int32_t (*local_mbus_bind_fn)(uint64_t,int32_t);
static local_mbus_bind_fn g_mbus_bind;
static int g_mbus_loaded;
static int32_t         g_inject_uid = -1;
static user_session_t g_users = USER_SESSION_INITIALIZER;
static volatile sig_atomic_t g_signal_stop;
static pthread_t g_klog_tid, g_manager_tid;
static int g_klog_started, g_manager_started, g_runtime_shutdown_done;
static atomic_int g_klog_stop;

typedef struct {
    pthread_t thread;
    slot_registry_token_t token;
    int started;
    int done;
} usb_worker_record_t;

static pthread_mutex_t g_usb_workers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_usb_workers_changed = PTHREAD_COND_INITIALIZER;
static usb_worker_record_t g_usb_workers[MAX_SLOTS];

static void signal_stop_handler(int signal_number) {
    (void)signal_number;
    g_signal_stop = 1;
}

/* ── Notification ─────────────────────────────────────────────────────── */
typedef struct { char _unk[45]; char message[3075]; } NotifyRequest;
static int notify(const char *fmt, ...) {
    NotifyRequest req; va_list ap;
    memset(&req, 0, sizeof(req));
    va_start(ap, fmt); vsnprintf(req.message, sizeof(req.message), fmt, ap); va_end(ap);
    errno = 0;
    int result = sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    int error = errno;
    if (result != 0 && gc_diag_once_claim(&g_notification_error_log)) {
        startup_klog_error("notification/send", error);
        gp_log("startup stage=notification/send failed result=0x%08x errno=%d (%s)\n",
               (unsigned)result, error, error ? strerror(error) : "none");
    }
    errno = error;
    return result;
}

/* Connection notices share a bounded limiter; enrollment notifications bypass it. */
static pthread_mutex_t g_notice_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_notice_time[6];
static void connection_notice(unsigned category,const char *fmt,...) {
    if(category>=6)return;
    struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return;
    uint64_t ms=(uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
    pthread_mutex_lock(&g_notice_lock);
    int allowed=!g_notice_time[category] || (ms>=g_notice_time[category] && ms-g_notice_time[category]>=5000);
    if(allowed)g_notice_time[category]=ms?ms:1;
    pthread_mutex_unlock(&g_notice_lock);
    if(!allowed)return;
    char message[256];va_list ap;va_start(ap,fmt);vsnprintf(message,sizeof(message),fmt,ap);va_end(ap);
    notify("%s",message);
}
/* The running big app's title id, for the raw feed's policy. */
static void feed_running_title(char *out, size_t n) {
    char title[SC2_ID_MAX + 1], active[SC2_ID_MAX + 1], override_id[SC2_ID_MAX + 1];
    sc2_select_status(title, active, override_id);
    snprintf(out, n, "%s", title);
}

static void notify_str(const char *m) { notify("%s", m); }

/* ── klog capture thread ──────────────────────────────────────────────── */
static uint64_t parse_hex_str(const char *s) {
    uint64_t v = 0;
    while (*s) {
        char c = *s++;
        if      (c >= '0' && c <= '9') v = (v<<4)|(c-'0');
        else if (c >= 'a' && c <= 'f') v = (v<<4)|(c-'a'+10);
        else if (c >= 'A' && c <= 'F') v = (v<<4)|(c-'A'+10);
        else break;
    }
    return v;
}

static void parse_klog_line(const char *line) {
    /* Our own log lines come back through /dev/klog too; one quoting a
     * DEVICE_ADDED line would otherwise be counted as a second device. */
    if (strstr(line, "[GC]") || strstr(line, "[Ghostpad]")) return;
    ds_handoff_klog_line(line);
    if (!strstr(line, "DEVICE_ADDED"))        return;
    if (!strstr(line, "subType:22"))          return;
    if (!strstr(line, "capabilityBattery:0")) return;
    const char *p = strstr(line, "DeviceId:0x");
    if (!p) p = strstr(line, "deviceId=0x");
    if (!p) return;
    p += 11;
    uint64_t id = parse_hex_str(p);
    if (!id) return;
    gp_log("klog: VDA device 0x%llx\n", (unsigned long long)id);
    ds_handoff_note_virtual(id);
}

static void *klog_capture_thread(void *arg) {
    (void)arg;
    char buf[512], line[1024]; size_t line_len = 0;
    int fd = open("/dev/klog", O_RDONLY);
    if (fd < 0) {
        gp_log("klog: /dev/klog errno=%d, trying TCP 127.0.0.1:3232\n", errno);
        struct sockaddr_in sin; int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) return NULL;
        memset(&sin,0,sizeof(sin)); sin.sin_family=AF_INET;
        sin.sin_addr.s_addr=inet_addr("127.0.0.1"); sin.sin_port=htons(3232);
        for (int r=0; r<10 && !runtime_is_stopping(); r++) {
            if (connect(sock,(struct sockaddr*)&sin,sizeof(sin))==0){fd=sock;gp_log("klog: connected\n");break;}
            runtime_sleep_ms(500);
        }
        if (fd<0){close(sock);return NULL;}
    }
    while (!runtime_is_stopping() && !atomic_load(&g_klog_stop)) {
        if (fd >= FD_SETSIZE) {
            gp_log("klog: descriptor exceeds select capacity; capture stopped\n");
            break;
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        struct timeval wait = { 0, 250000 };
        int ready = select(fd + 1, &readable, NULL, NULL, &wait);
        if (ready == 0) continue;
        if (ready < 0) {
            if (errno == EINTR) continue;
            gp_log("klog: select failed errno=%d\n", errno);
            break;
        }
        ssize_t len = read(fd, buf, sizeof(buf));
        if (len < 0) { if (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK) continue; break; }
        if (len == 0) { gp_log("klog: capture stream closed\n"); break; }
        for (ssize_t i=0; i<len; i++) {
            char c = buf[i];
            if (c=='\n'||line_len>=sizeof(line)-1){line[line_len]='\0';parse_klog_line(line);line_len=0;}
            else if (c!='\r') line[line_len++]=c;
        }
    }
    close(fd); return NULL;
}

static int klog_observer_start(void) {
    if (g_klog_started) return 0;
    atomic_store(&g_klog_stop, 0);
    if (pthread_create(&g_klog_tid, NULL, klog_capture_thread, NULL) != 0)
        return -1;
    g_klog_started = 1;
    return 0;
}

static int klog_observer_stop(void) {
    if (!g_klog_started) return 0;
    atomic_store(&g_klog_stop, 1);
    int result = pthread_join(g_klog_tid, NULL);
    if (result == 0) g_klog_started = 0;
    return result;
}

/* ── VDI injection ────────────────────────────────────────────────────── */
typedef struct {
    steam_legacy_input_state_t steam_input;
    sc2_input_state_t sc2_input;
    uint32_t inject_count;
    int bind_ok, bind_attempted, previous_ps;
    int32_t observed_handle;
    uint64_t queued_ps_until, last_bind_check;
    int queued_ps;
    int32_t last_vdi_ret;
    slot_recovery_t recovery;
    uint64_t last_vda_attempt_ms;
    int vda_skipped_logged;
    uint64_t remote_next_ms;
    int remote_active;
} usb_session_state_t;

static int slot_virtual_ready(slot_registry_token_t token) {
    slot_registry_entry_t entry;
    return slot_registry_snapshot(&g_slots, token, &entry) == SLOT_REGISTRY_OK &&
           entry.state == SLOT_REGISTRY_ACTIVE && entry.virtual_ready && !entry.virtual_deleting && !entry.virtual_retiring;
}

static int monotonic_ms(uint64_t *ms);

/* Direct registration binds the descriptor's real account field. A published
 * upstream coexistence failure means connected/unknown native state must defer.
 * Read-only queries only; no native Open, disconnect, reassignment or ID logs. */
static int32_t direct_hid_target(void) {
    if(runtime_is_stopping() || sc2_pause_is_active() || power_session_paused(&g_power))return -1;
    int32_t users[4]={-1,-1,-1,-1},foreground=-1;
    int list=sceUserServiceGetLoginUserIdList(users);
    int fg=sceUserServiceGetForegroundUser(&foreground);
    int read=-1,connected=1;
    if(!list && !fg && foreground>0 && vda_user_list_valid(users)) {
        int32_t native=scePadGetHandle(foreground,0,0);
        if(native>0) {
            ScePadData data;memset(&data,0,sizeof(data));
            read=scePadReadState(native,&data);connected=data.connected!=0;
        }
    }
    return vda_bind_target(list,users,fg,foreground,read,connected);
}
static int hid_authorize_user(int32_t user,void *context) {
    (void)context;return user>0 && direct_hid_target()==user;
}

/* Explicit Steam/PS press only. GetHandle/ReadState are read-only native
 * protection checks and NEVER establish virtual ownership. No pad is opened,
 * disconnected or unbound. An unknown native state leaves the OS picker path. */
static void bind_owned_vda(const slot_registry_entry_t *entry,usb_session_state_t *session) {
    if(g_runtime_policy.enable_direct_hid)return;
    if(!entry->virtual_correlated || !entry->virtual_device_id || session->bind_attempted)return;
    uint64_t check_ms;
    if(monotonic_ms(&check_ms)!=0 || (session->last_bind_check && check_ms>=session->last_bind_check &&
       check_ms-session->last_bind_check<5000))return;
    session->last_bind_check=check_ms;
    int32_t users[4]={-1,-1,-1,-1},foreground=-1;
    int list=sceUserServiceGetLoginUserIdList(users);
    int fg=sceUserServiceGetForegroundUser(&foreground);
    int native_result=-1,native_connected=1;
    if(!list && !fg && foreground>0) {
        int32_t native=scePadGetHandle(foreground,0,0);
        if(native>0 && native!=entry->virtual_handle) {
            ScePadData data;memset(&data,0,sizeof(data));
            native_result=scePadReadState(native,&data);native_connected=data.connected!=0;
        }
    }
    int32_t target=vda_bind_target(list,users,fg,foreground,native_result,native_connected);
    if(target<=0) {
        gp_log("VDA local bind deferred: login=0x%08x foreground=0x%08x native-read=0x%08x native-connected=%d; using console picker\n",
               (uint32_t)list,(uint32_t)fg,(uint32_t)native_result,native_connected);
        return;
    }
    if(!g_mbus_loaded) {
        g_mbus_loaded=1;
        g_mbus_module=dlopen("/system/common/lib/libSceMbus.sprx",RTLD_NOW|RTLD_LOCAL);
        if(!g_mbus_module)g_mbus_module=dlopen("libSceMbus.sprx",RTLD_NOW|RTLD_LOCAL);
        if(g_mbus_module) {
            void *symbol=dlsym(g_mbus_module,"sceMbusBindDeviceWithUserId");
            _Static_assert(sizeof(symbol)==sizeof(g_mbus_bind),"MBus function pointer size");
            memcpy(&g_mbus_bind,&symbol,sizeof(symbol));
        }
    }
    if(!g_mbus_bind) {gp_log("VDA local MBus symbol unavailable; using console picker\n");return;}
    /* Module resolution can take time: recheck selection and native state
     * immediately before the only side effect. Unknown/changed state refuses. */
    int32_t confirm[4]={-1,-1,-1,-1},selected=-1;
    if(sceUserServiceGetLoginUserIdList(confirm)!=0 ||
       sceUserServiceGetForegroundUser(&selected)!=0 || selected!=target ||
       memcmp(confirm,users,sizeof(users)) || sc2_pause_is_active() || runtime_is_stopping())return;
    int32_t native=scePadGetHandle(target,0,0);ScePadData native_data;memset(&native_data,0,sizeof(native_data));
    if(native<=0 || native==entry->virtual_handle || scePadReadState(native,&native_data)!=0 || native_data.connected)return;
    session->bind_attempted=1;
    int result=g_mbus_bind(entry->virtual_device_id,target);
    session->bind_ok=result==0;
    gp_log("VDA local bind: ret=0x%08x; native controller operations=0\n",(uint32_t)result);
    if(result)connection_notice(2,"SteamController-PS5: virtual controller ready; choose a profile on the console");
}

static void inject_pad(slot_registry_token_t token, int slot,
                       usb_session_state_t *session, const ScePadData *pad) {
    slot_registry_entry_t entry;
    if(!session || !pad || slot_registry_snapshot(&g_slots,token,&entry)!=0)return;
    user_session_snapshot_t users;user_session_snapshot(&g_users,&users);
    if(entry.state!=SLOT_REGISTRY_ACTIVE || entry.virtual_retiring || entry.virtual_deleting ||
       sc2_pause_is_active() || users.logged_out || power_session_paused(&g_power)) {
        session->queued_ps=0;session->queued_ps_until=0;return;
    }
    if(!entry.virtual_ready || session->recovery.pending) {
        if(entry.virtual_creating && (pad->buttons&SCE_PAD_BUTTON_PS))session->queued_ps=1;
        return;
    }
    ScePadData fresh=*pad;uint64_t now=0;
    if(monotonic_ms(&now)!=0)return;
    if(session->queued_ps) {session->queued_ps=0;session->queued_ps_until=now+150;}
    if(session->queued_ps_until && now<session->queued_ps_until)fresh.buttons|=SCE_PAD_BUTTON_PS;
    else session->queued_ps_until=0;
    pad=&fresh;
    int32_t h = entry.virtual_handle;
    if(session->observed_handle!=h) {
        session->observed_handle=h;session->bind_ok=0;session->bind_attempted=0;session->previous_ps=0;
    }
    int ps=(pad->buttons&SCE_PAD_BUTTON_PS)!=0;
    if(ps && !session->previous_ps)bind_owned_vda(&entry,session);
    session->previous_ps=ps;
    int vr = submit_virtual(h, pad);
    if(vr && g_runtime_policy.enable_direct_hid){
        int insert_error = errno;
        /* The pad may not accept input yet (EAGAIN/EBUSY) immediately after
         * creation or user assignment. Keep the session and retry next frame;
         * only a permanent error warrants owned neutralization/shutdown. */
        if (hid_insert_error_is_transient(insert_error)) {
            if (gc_diag_once_claim(&g_direct_hid_transient_log))
                gp_log("direct HID insert transient errno=%d; retrying next frame\n", insert_error);
        } else {
            gp_log("direct HID input rejected errno=%d; stopping for owned neutralization/cleanup\n", insert_error);
            runtime_request_stop();
        }
    }
    session->last_vdi_ret = vr;
    uint32_t n = ++session->inject_count;
    if ((n % 600) == 0)
        gp_log("slot[%d] VDI #%u ret=0x%08x\n", slot, n, (uint32_t)vr);
    if (vr != 0 && gc_diag_once_claim(&g_vdi_error_log))
        gp_log("VDI error 0x%08x direct-hid=%d errno=%d\n", (uint32_t)vr,g_runtime_policy.enable_direct_hid,g_runtime_policy.enable_direct_hid?errno:0);
}

/* PS4-style feedback read back from the owned virtual pad. PS5-native
 * haptics are converted to DualSense haptic audio and leave the motors at 0,
 * so this only restores classic vibration; game hooks remain the only path
 * for PS5 haptics. Hooks own the rumble state while their worker is active. */
static int remote_setting_lookup(const char *name, void **address,
                                 void *context) {
    (void)context;
    if (!name || !address) { errno = EINVAL; return -1; }
    *address = NULL;
    void *module = dlopen("libScePad.sprx", RTLD_NOW | RTLD_LOCAL);
    if (!module) { errno = ENOSYS; return -1; }
    void *resolved = dlsym(module, name);
    int saved_error = resolved ? 0 : ENOSYS;
    int close_result = dlclose(module);
    if (!resolved) { errno = saved_error; return -1; }
    /* libScePad is also a required ELF dependency. If dlclose reports an
     * error, this one-time lookup cannot accumulate references on later polls. */
    if (close_result != 0 && gc_diag_once_claim(&g_remote_setting_dlclose_diag))
        gp_log("optional API stage=remote-setting/dlclose failed errno=%d (%s); one lookup retained until process exit\n",
               errno, strerror(errno));
    *address = resolved;
    return 0;
}

static void remote_setting_resolve_once(void) {
    if (runtime_remote_setting_resolve(remote_setting_lookup, NULL,
                                       &g_remote_setting_fn) != 0)
        g_remote_setting_resolve_error = errno ? errno : ENOSYS;
}

static void poll_remote_rumble(slot_registry_token_t token,
                               usb_session_state_t *session, int slot) {
    (void)slot;
    if (!session) return;
    if (!sc2_haptic_session_is_owner(token)) {
        session->remote_active = 0;
        return;
    }
    if (game_hooks_worker_active()) {
        runtime_remote_setting_stop(&session->remote_active,
                                    sc2_haptic_rumble_set);
        return;
    }
    slot_registry_entry_t entry;
    if (slot_registry_snapshot(&g_slots, token, &entry) != SLOT_REGISTRY_OK ||
        !entry.virtual_ready || entry.virtual_handle <= 0) {
        runtime_remote_setting_stop(&session->remote_active,
                                    sc2_haptic_rumble_set);
        return;
    }
    uint64_t now = 0;
    if (monotonic_ms(&now) != 0) {
        runtime_remote_setting_stop(&session->remote_active,
                                    sc2_haptic_rumble_set);
        return;
    }
    if (session->remote_next_ms && now < session->remote_next_ms) return;
    session->remote_next_ms = now + 16;
    int resolve_result = pthread_once(&g_remote_setting_once,
                                      remote_setting_resolve_once);
    if (resolve_result != 0) {
        runtime_remote_setting_stop(&session->remote_active,
                                    sc2_haptic_rumble_set);
        if (gc_diag_once_claim(&g_remote_setting_diag))
            gp_log("optional API stage=remote-setting/resolve failed error=%d (%s); controller remains active\n",
                   resolve_result, strerror(resolve_result));
        return;
    }
    int32_t api_result = 0;
    runtime_remote_result_t result = runtime_remote_setting_poll(
        g_remote_setting_fn, entry.virtual_handle, &session->remote_active,
        sc2_haptic_remote_values, sc2_haptic_rumble_set, &api_result);
    if (result != RUNTIME_REMOTE_OK && result != RUNTIME_REMOTE_IDLE &&
        gc_diag_once_claim(&g_remote_setting_diag)) {
        if (result == RUNTIME_REMOTE_OPTIONAL_UNAVAILABLE)
            gp_log("optional API stage=remote-setting/resolve unavailable errno=%d (%s); vibration forwarding disabled; controller remains active\n",
                   g_remote_setting_resolve_error,
                   strerror(g_remote_setting_resolve_error));
        else if (result == RUNTIME_REMOTE_READ_FAILED)
            gp_log("optional API stage=remote-setting/read failed result=0x%08x; vibration stopped\n",
                   (unsigned)api_result);
        else
            gp_log("optional API stage=remote-setting/decode failed; vibration stopped\n");
    }
}

static int neutralize_vda_handle(int32_t handle) {
    ScePadData neutral;
    memset(&neutral, 0, sizeof(neutral));
    neutral.leftStick.x = neutral.leftStick.y = 128;
    neutral.rightStick.x = neutral.rightStick.y = 128;
    neutral.connected = 1;
    neutral.quat.w = 1.0f;
    neutral.accel.y = 1.0f;
    int result = submit_virtual(handle, &neutral);
    if (result != 0)
        gp_log("VDA neutral report failed handle=0x%x ret=0x%08x; delete remains the final neutralization step\n",
               (uint32_t)handle, (uint32_t)result);
    return result;
}

static int runtime_cancel_requested(void *context) {
    (void)context;
    return runtime_is_stopping() || power_session_paused(&g_power);
}

static int persist_runtime_policy(const runtime_policy_t *policy) {
    char text[RUNTIME_POLICY_MAX_BYTES];
    int n = runtime_policy_serialize(policy, text, sizeof(text));
    if (n <= 0) return -1;
    return private_text_replace(RUNTIME_POLICY_PATH, text, (size_t)n);
}

static void set_message(char *message, size_t capacity, const char *text) {
    if (message && capacity) snprintf(message, capacity, "%s", text);
}

int runtime_feature_set_handoff(int on, char *message, size_t capacity) {
    pthread_mutex_lock(&g_feature_lock);
    if (runtime_is_stopping()) {
        set_message(message, capacity, "Payload is stopping");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    if (on && g_runtime_policy.enable_direct_hid) {
        set_message(message, capacity, "Disable ENABLE_DIRECT_HID before enabling hand-off");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    int started_observer = 0;
    if (on) {
        if (!g_klog_started) {
            if (klog_observer_start() != 0) {
                set_message(message, capacity, "System-log observer could not start");
                pthread_mutex_unlock(&g_feature_lock);
                return -1;
            }
            started_observer = 1;
        }
        ds_handoff_start();
        if (ds_handoff_set_enabled(1) != 0) {
            if (started_observer) klog_observer_stop();
            set_message(message, capacity, "DualSense hand-off could not be enabled");
            pthread_mutex_unlock(&g_feature_lock);
            return -1;
        }
    } else {
        ds_handoff_suspend();
    }
    runtime_policy_t next = g_runtime_policy;
    next.enable_ds_handoff = on ? 1 : 0;
    if (persist_runtime_policy(&next) != 0) {
        if (on) {
            ds_handoff_suspend();
            if (started_observer) klog_observer_stop();
        } else {
            ds_handoff_start();
            ds_handoff_set_enabled(1);
        }
        set_message(message, capacity, "Runtime policy could not be saved");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    g_runtime_policy = next;
    set_message(message, capacity, on ? "DualSense hand-off enabled" : "DualSense hand-off disabled");
    pthread_mutex_unlock(&g_feature_lock);
    return 0;
}

int runtime_feature_set_bridge(int on, char *message, size_t capacity) {
    pthread_mutex_lock(&g_feature_lock);
    if (runtime_is_stopping()) {
        set_message(message, capacity, "Payload is stopping");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    if (on && g_runtime_policy.enable_direct_hid) {
        set_message(message, capacity, "Disable ENABLE_DIRECT_HID before enabling the bridge check");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    int started_worker = 0, deferred = 0;
    if (on) {
        if (g_inject_uid <= 0) deferred = 1;
        else if (!bridge_probe_enabled()) {
            bridge_probe_start(g_inject_uid);
            if (!bridge_probe_enabled()) {
                set_message(message, capacity, "Bridge check worker could not start");
                pthread_mutex_unlock(&g_feature_lock);
                return -1;
            }
            started_worker = 1;
        }
    } else if (bridge_probe_stop() != 0) {
        set_message(message, capacity, "Bridge check worker did not stop");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    runtime_policy_t next = g_runtime_policy;
    next.enable_bridge_probe = on ? 1 : 0;
    if (persist_runtime_policy(&next) != 0) {
        if (on && started_worker) bridge_probe_stop();
        else if (!on) bridge_probe_start(g_inject_uid);
        set_message(message, capacity, "Runtime policy could not be saved");
        pthread_mutex_unlock(&g_feature_lock);
        return -1;
    }
    g_runtime_policy = next;
    bridge_probe_set_policy(on);
    set_message(message, capacity, on ? (deferred ?
        "Enabled; restart the payload after a user logs in to start the worker" :
        "Game-bridge check enabled") : "Game-bridge check disabled");
    pthread_mutex_unlock(&g_feature_lock);
    return 0;
}

static void load_runtime_policy(runtime_policy_t *policy) {
    int result = runtime_policy_load_file(RUNTIME_POLICY_PATH, policy);
    if (result < 0) {
        gp_log("runtime policy: invalid/unsafe file at %s; optional services disabled\n",
               RUNTIME_POLICY_PATH);
    }

    if (result == RUNTIME_POLICY_MISSING) gp_log("runtime policy: first launch; authenticated WebUI enabled\n");
    gp_log("runtime policy: opt-ins bridge=%d hooks=%d dualsense=%d webui=%d\n",
           policy->enable_bridge_probe, policy->enable_game_hooks,
           policy->enable_ds_handoff, policy->enable_webui);
}

/* ── ugen detection ───────────────────────────────────────────────────── */
#define VID_NATIVE  0x2dc8u
#define PID_NATIVE  0x310bu
#define VID_SWITCH  0x057eu
#define PID_SWITCH  0x2009u
#define VID_XBOX    0x045eu
#define PID_XBOX    0x02eau

#define MAX_UGEN_DEVS 64

/* Scan /dev for every ugen* entry (all buses — the PS5's internal USB
 * devices live on ugen0.x / ugen1.x, external controllers on ugen2.x but
 * that has been seen to vary, so we no longer hardcode which bus a
 * controller shows up on). */
static int scan_ugen_devices(char paths[][32], int max) {
    static int last_n = -1, last_err = -1;
    int n = 0, err = 0;
    DIR *d = opendir("/dev");
    if (d) {
        struct dirent *e;
        while (n < max && (e = readdir(d)) != NULL) {
            if (strncmp(e->d_name, "ugen", 4) != 0) continue;
            snprintf(paths[n], 32, "/dev/%s", e->d_name);
            n++;
        }
        closedir(d);
    } else {
        err = errno;
    }

    if (n != last_n || err != last_err) {          /* log only on change */
        if (!d) gp_log("scan: opendir(/dev) failed errno=%d\n", err);
        else {
            gp_log("scan: %d ugen node(s) in /dev\n", n);
            for (int i = 0; i < n; i++) gp_log("scan:   %s\n", paths[i]);
        }
        last_n = n; last_err = err;
    }

    /* Fallback: /dev not listable (or lists nothing) — try paths directly.
     * open() on a missing node just fails with ENOENT, which probe ignores. */
    if (n == 0) {
        for (int bus = 0; bus <= 3 && n < max; bus++)
            for (int dev = 1; dev <= 12 && n < max; dev++)
                snprintf(paths[n++], 32, "/dev/ugen%d.%d", bus, dev);
        if (last_n == 0 && err == last_err) { /* already logged */ }
    }
    return n;
}

/* Log a per-path failure once (so a 2s rescan doesn't spam the log). */
static int ugen_err_logged(const char *path, int code) {
    static char seen[MAX_UGEN_DEVS][32];
    static int  codes[MAX_UGEN_DEVS];
    static int  n_seen = 0;
    for (int i = 0; i < n_seen; i++)
        if (!strcmp(seen[i], path)) { if (codes[i] == code) return 1; codes[i] = code; return 0; }
    if (n_seen < MAX_UGEN_DEVS) {
        strncpy(seen[n_seen], path, 31); seen[n_seen][31] = 0; codes[n_seen] = code; n_seen++;
    }
    return 0;
}

/* Log a given device's VID:PID/product once, not on every 2s scan pass. */
static int ugen_already_logged(const char *path) {
    static char seen[MAX_UGEN_DEVS][32];
    static int  n_seen = 0;
    for (int i = 0; i < n_seen; i++) if (!strcmp(seen[i], path)) return 1;
    if (n_seen < MAX_UGEN_DEVS) { strncpy(seen[n_seen], path, 31); seen[n_seen][31] = 0; n_seen++; }
    return 0;
}

/* Read VID:PID. The PS5 kernel rejects USB_GET_DEVICEINFO (ENOTTY), so try
 * three routes: DEVICEINFO, the standard device descriptor ioctl, and a raw
 * GET_DESCRIPTOR control request. Logs which one worked (once per path). */
static int ugen_err_logged(const char *path, int code);
static int get_vid_pid(int fd, const char *path, uint16_t *vid, uint16_t *pid) {
    struct usb_device_info di; memset(&di,0,sizeof(di));
    if (ioctl(fd,USB_GET_DEVICEINFO,&di) == 0) {
        *vid = di.udi_vendorNo; *pid = di.udi_productNo; return 1;
    }
    int e1 = errno;

    struct usb_device_descriptor dd; memset(&dd,0,sizeof(dd));
    if (ioctl(fd,USB_GET_DEVICE_DESC,&dd) == 0 &&
        steam_usb_device_identity((const uint8_t *)&dd, sizeof(dd), vid, pid)) return 2;
    int e2 = errno;

    uint8_t raw[18]; memset(raw,0,sizeof(raw));
    struct usb_ctl_request req; memset(&req,0,sizeof(req));
    req.ucr_data = raw;
    req.ucr_request.bmRequestType = 0x80;          /* device-to-host, standard, device */
    req.ucr_request.bRequest      = 0x06;          /* GET_DESCRIPTOR */
    USETW(req.ucr_request.wValue,  0x0100);        /* DEVICE descriptor */
    USETW(req.ucr_request.wIndex,  0);
    USETW(req.ucr_request.wLength, sizeof(raw));
    if (ioctl(fd,USB_DO_REQUEST,&req) == 0 &&
        steam_usb_device_identity(raw, req.ucr_actlen, vid, pid)) return 3;
    int e3 = errno;

    if (!ugen_err_logged(path, 2000 + e1 * 100 + e2 * 10 + e3))
        gp_log("probe: %s no VID/PID (deviceinfo errno=%d, device_desc errno=%d, ctrl_req errno=%d)\n",
               path, e1, e2, e3);
    return 0;
}

/* Probe only the read-only device identity. Unknown devices never enter USBFS,
 * trigger endpoint guesses, or have an interface driver detached. */
static int probe_one_path(const char *path, uint16_t *out_vid, uint16_t *out_pid) {
    int fd = open(path, O_RDWR|O_NONBLOCK);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT && !ugen_err_logged(path, e))
            gp_log("probe: %s open failed errno=%d\n", path, e);
        return 0;
    }

    uint16_t vid = 0, pid = 0;
    int how = get_vid_pid(fd, path, &vid, &pid);
    int have_di = how != 0;

    if (have_di && !ugen_already_logged(path)) {
        gp_log("probe: %s VID=%04x PID=%04x (via %s)\n", path, vid, pid,
               how == 1 ? "deviceinfo" : how == 2 ? "device_desc" : "ctrl_req");
    }

    if (have_di && steam_usb_is_sc2_device(vid, pid)) {
        gp_log("probe: %s VID=%04x PID=%04x → Steam Controller\n",
               path,vid,pid);
        *out_vid=vid; *out_pid=pid;
        close(fd);
        return 1;
    }
    close(fd);
    return 0;
}

/* ── Create VDA for a slot ────────────────────────────────────────────── */
enum { VDA_LOG_SOURCE_NONE, VDA_LOG_SOURCE_DEVICE, VDA_LOG_SOURCE_LOOPBACK };
static int vda_loopback_log_open(void) {
    int sock=socket(AF_INET,SOCK_STREAM,0);
    if(sock<0)return -1;
    if(sock>=FD_SETSIZE) {close(sock);errno=EMFILE;return -1;}
    if(fcntl(sock,F_SETFL,O_NONBLOCK)!=0) {int error=errno;close(sock);errno=error;return -1;}
    struct sockaddr_in address;memset(&address,0,sizeof(address));
    address.sin_family=AF_INET;address.sin_port=htons(3232);address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    int result=connect(sock,(struct sockaddr*)&address,sizeof(address));
    if(result!=0 && errno==EINPROGRESS) {
        fd_set writable;FD_ZERO(&writable);FD_SET(sock,&writable);
        struct timeval timeout={0,50000};
        result=select(sock+1,NULL,&writable,NULL,&timeout);
        if(result>0) {
            int error=0;socklen_t size=sizeof(error);
            result=getsockopt(sock,SOL_SOCKET,SO_ERROR,&error,&size);
            if(!result && error){errno=error;result=-1;}
        } else {if(!result)errno=ETIMEDOUT;result=-1;}
    }
    if(result<0) {int error=errno;close(sock);errno=error;return -1;}
    return sock;
}
static int vda_log_open(int *source) {
    if(source)*source=VDA_LOG_SOURCE_NONE;
    int fd=g_klog_started ? -1 : open("/dev/klog",O_RDONLY|O_NONBLOCK);
    if(fd>=0) {if(source)*source=VDA_LOG_SOURCE_DEVICE;return fd;}
    fd=vda_loopback_log_open();
    if(fd>=0 && source)*source=VDA_LOG_SOURCE_LOOPBACK;
    return fd;
}
static int vda_loopback_log_open_callback(void *context) {
    (void)context;
    return vda_loopback_log_open();
}
static const char *vda_log_source_name(int source) {
    return source==VDA_LOG_SOURCE_DEVICE ? "/dev/klog" :
           source==VDA_LOG_SOURCE_LOOPBACK ? "loopback" : "unavailable";
}
static int monotonic_ms(uint64_t *ms) {
    struct timespec now;if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return -1;
    *ms=(uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;return 0;
}
static int32_t create_vda_for_slot(int slot, int *out_bind_ok) {
    struct { int32_t size; int32_t creation_word; int32_t pad[6]; } vdp;
    pthread_mutex_lock(&g_vda_create_lock);
    if(out_bind_ok)*out_bind_ok=0;
    slot_registry_entry_t entry;uint64_t now=0;
    if(g_pending_vda.active || slot<0 || slot_registry_snapshot_index(&g_slots,(uint32_t)slot,&entry) ||
       !entry.virtual_creating || power_session_paused(&g_power) || monotonic_ms(&now)!=0) {
        pthread_mutex_unlock(&g_vda_create_lock);return VDA_CREATE_SKIPPED;
    }
    if(g_runtime_policy.enable_direct_hid) {
        pthread_mutex_lock(&g_hid_lock);
        int32_t user=direct_hid_target();
        int h=hid_backend_create(&g_hid,&g_hid_ops,user,NULL);
        int error=errno;pthread_mutex_unlock(&g_hid_lock);
        diagnostics_vda_result(1,h>0?0:-error);
        gp_log("direct HID Add: %s errno=%d; no klog/MBus fallback\n",h>0?"owned receipt":"blocked",h>0?0:error);
        pthread_mutex_unlock(&g_vda_create_lock);return h;
    }
    /* A concurrent legacy reader requires an independent loopback stream.
     * Keep the bounded fallback for a genuine EILSEQ read error; the earlier
     * reported target errno84 was EOVERFLOW from our own drain limit.
     * Every other read error remains fail-closed. */
    int log_source=VDA_LOG_SOURCE_NONE;
    int fd=vda_log_open(&log_source);
    int fallback_attempted=0,primary_error=0;
    vda_pending_fallback_open_fn fallback_open=
        log_source==VDA_LOG_SOURCE_DEVICE ? vda_loopback_log_open_callback : NULL;
    int reader_result=vda_pending_reader_begin_recover(&g_pending_vda.reader,fd,
        fallback_open,NULL,now,&fallback_attempted,&primary_error);
    if(fallback_attempted) {
        log_source=VDA_LOG_SOURCE_LOOPBACK;
        if(reader_result==0)
            gp_log("slot[%d] VDA log reader recovered: /dev/klog errno=%d; using fresh loopback stream\n",
                   slot,primary_error);
        else
            gp_log("slot[%d] VDA log fallback failed: /dev/klog errno=%d loopback errno=%d\n",
                   slot,primary_error,g_pending_vda.reader.observation.summary.error);
    }
    if(reader_result!=0) {
        diagnostics_vda_pending(g_pending_vda.reader.observation.summary);
        gp_log("slot[%d] VDA not attempted: bounded fresh log unavailable source=%s errno=%d\n",slot,
               vda_log_source_name(log_source),
               g_pending_vda.reader.observation.summary.error);
        pthread_mutex_unlock(&g_vda_create_lock);return VDA_CREATE_SKIPPED;
    }
    gp_log("slot[%d] VDA bounded fresh log ready source=%s\n",slot,vda_log_source_name(log_source));
    /* Opening/draining a large backlog must not consume the event window.
     * Refresh before Add; never reset parser state or discard its partial-line
     * guard, and never attempt Add if the clock/window cannot be established. */
    int window_ready=0;
    if(monotonic_ms(&now)!=0) {
        int error=errno ? errno : EIO;
        vda_pending_reader_close(&g_pending_vda.reader);
        vda_pending_fail(&g_pending_vda.reader.observation,VDA_PENDING_CLOCK_ERROR,error);
    } else window_ready=vda_pending_reader_start_window(&g_pending_vda.reader,now)==0;
    if(!window_ready) {
        diagnostics_vda_pending(g_pending_vda.reader.observation.summary);
        gp_log("slot[%d] VDA not attempted: fresh observation window unavailable errno=%d\n",
               slot,g_pending_vda.reader.observation.summary.error);
        pthread_mutex_unlock(&g_vda_create_lock);return VDA_CREATE_SKIPPED;
    }
    _Static_assert(sizeof(vdp)==32,"inherited AddDevice input size");
    memset(&vdp,0,sizeof(vdp));vdp.size=sizeof(vdp);vdp.creation_word=1;
    int ret=scePadVirtualDeviceAddDevice(&vdp,VIRTUAL_DEVICE_TYPE_DUALSENSE);
    diagnostics_vda_result(1,ret);
    vda_result_t outcome=vda_result_classify(ret,vdp.pad);diagnostics_vda_observation(outcome);
    gp_log("slot[%d] VDA ret=0x%08x; output-word change mask=0x%02x\n",slot,(uint32_t)ret,outcome.changed_words);
    if(outcome.kind==VDA_RESULT_ASSIGNMENT_PENDING) {
        g_pending_vda.token=entry.token;g_pending_vda.active=1;g_pending_vda.cancelled=0;
        user_session_snapshot_t users;user_session_snapshot(&g_users,&users);
        g_pending_vda.logout_epoch=users.logout_epoch;
        diagnostics_vda_pending(g_pending_vda.reader.observation.summary);
        connection_notice(2,"SteamController-PS5: virtual controller pending; identifying once. Keep other controller payloads stopped.");
        pthread_mutex_unlock(&g_vda_create_lock);return VDA_ASYNC_HANDLE;
    }
    vda_pending_reader_close(&g_pending_vda.reader);
    int32_t handle=(ret > 0) ? ret : -1;
    gp_log("slot[%d] VDA direct receipt: %s\n",slot,handle>0 ? "ready" : "unresolved; retries inhibited");
    pthread_mutex_unlock(&g_vda_create_lock);return handle;
}

/* Steam Controller actually being used (not just awake): a button, or a
 * stick/trigger well past rest. Wakes the DualSense hand-off. */
static int sc2_pad_in_use(const ScePadData *p) {
    if (p->buttons) return 1;
    int v[4] = { p->leftStick.x, p->leftStick.y, p->rightStick.x, p->rightStick.y };
    for (int i = 0; i < 4; i++) if (v[i] < 128 - 40 || v[i] > 128 + 40) return 1;
    return p->analogButtons.l2 > 40 || p->analogButtons.r2 > 40;
}

typedef struct {
    int slot;
    const char *why;
} vda_delete_context_t;

static int delete_vda_handle(int32_t handle, void *opaque) {
    vda_delete_context_t *context = (vda_delete_context_t *)opaque;
    (void)neutralize_vda_handle(handle);
    int result;
    if(g_runtime_policy.enable_direct_hid){pthread_mutex_lock(&g_hid_lock);
        result=hid_backend_delete(&g_hid,&g_hid_ops,handle,NULL);pthread_mutex_unlock(&g_hid_lock);
    }else result=scePadVirtualDeviceDeleteDevice(handle);
    diagnostics_vda_result(0,result);
    if (result != 0)
        gp_log("slot[%d] VDA delete handle=0x%x failed (%s), ret=0x%08x\n",
               context->slot, (uint32_t)handle, context->why, (uint32_t)result);
    return result;
}

static int delete_slot_vda(slot_registry_token_t token, int slot,
                           const char *why) {
    vda_delete_context_t context = { slot, why };
    return slot_registry_delete_virtual(&g_slots, token, delete_vda_handle,
                                        &context);
}

/* Progress is nonblocking and bounded, under the same global Add lock.
 * Cancellation still identifies the device before owned cleanup; it never
 * abandons a reservation or creates a replacement during failed deletion. */
static void pending_vda_poll(int eligible) {
    pthread_mutex_lock(&g_vda_create_lock);
    if(!g_pending_vda.active) {pthread_mutex_unlock(&g_vda_create_lock);return;}
    slot_registry_entry_t entry;user_session_snapshot_t users;
    user_session_snapshot(&g_users,&users);
    if(!eligible || runtime_is_stopping() || sc2_pause_is_active() ||
       !sc2_haptic_session_is_owner(g_pending_vda.token) || users.logged_out ||
       users.logout_epoch!=g_pending_vda.logout_epoch ||
       slot_registry_snapshot(&g_slots,g_pending_vda.token,&entry)!=0 ||
       entry.state==SLOT_REGISTRY_RELEASING)g_pending_vda.cancelled=1;
    uint64_t now=0;
    if(monotonic_ms(&now)!=0) {
        int error=errno;vda_pending_reader_close(&g_pending_vda.reader);
        vda_pending_fail(&g_pending_vda.reader.observation,VDA_PENDING_CLOCK_ERROR,error);
    }
    if(!vda_pending_reader_poll(&g_pending_vda.reader,now)) {
        pthread_mutex_unlock(&g_vda_create_lock);return;
    }
    uint64_t id=vda_pending_candidate(&g_pending_vda.reader.observation);
    /* Protect every currently logged-in user's existing pad handle. These
     * lookups can reject a candidate; they can never supply one. */
    if(id) {
        int32_t logged[4]={-1,-1,-1,-1};
        int read_result=sceUserServiceGetLoginUserIdList(logged);
        if(read_result || !vda_user_list_valid(logged)) {
            gp_log("VDA candidate rejected: login-list result=0x%08x valid=%d\n",(uint32_t)read_result,vda_user_list_valid(logged));
            id=0;vda_pending_fail(&g_pending_vda.reader.observation,VDA_PENDING_REJECTED,EIO);
        } else for(unsigned i=0;i<4;i++)if(logged[i]>0 && scePadGetHandle(logged[i],0,0)==(int32_t)(uint32_t)id) {
            id=0;vda_pending_fail(&g_pending_vda.reader.observation,VDA_PENDING_REJECTED,EBUSY);break;
        }
    }
    vda_delete_context_t context={(int)g_pending_vda.token.index,"pending registration cancelled"};
    slot_lifecycle_ops_t ops={.delete_virtual=delete_vda_handle};
    int result=slot_lifecycle_finish_pending(&g_slots,g_pending_vda.token,id,g_pending_vda.cancelled,&ops,&context);
    diagnostics_vda_pending(g_pending_vda.reader.observation.summary);
    gp_log("slot[%u] VDA pending result: %s; events=%u distinct=%u malformed=%u truncated=%u errno=%d cancelled=%d registry=%d; event correlation is experimental\n",
        g_pending_vda.token.index,vda_pending_name(g_pending_vda.reader.observation.summary.status),
        g_pending_vda.reader.observation.summary.virtual_events,g_pending_vda.reader.observation.summary.distinct_virtuals,
        g_pending_vda.reader.observation.summary.malformed,g_pending_vda.reader.observation.summary.truncated,
        g_pending_vda.reader.observation.summary.error,g_pending_vda.cancelled,result);
    if(!result && id && !g_pending_vda.cancelled)
        connection_notice(1,"SteamController-PS5: virtual DualSense ready — press Steam/PS to select a profile");
    else if(!id)connection_notice(2,"SteamController-PS5: virtual controller identification unresolved. Do not repeatedly reload; download diagnostics.");
    memset(&g_pending_vda.reader.observation,0,sizeof(g_pending_vda.reader.observation));
    g_pending_vda.active=0;
    pthread_mutex_unlock(&g_vda_create_lock);
}

static int worker_create_virtual(uint32_t slot,int32_t *handle,int *bind_ok,void *context) {
    (void)context;*handle=create_vda_for_slot((int)slot,bind_ok);
    if(*handle==VDA_CREATE_SKIPPED){*handle=-1;return SLOT_LIFECYCLE_CREATE_SKIPPED;}
    if(*handle==VDA_ASYNC_HANDLE){*handle=-1;return SLOT_LIFECYCLE_CREATE_PENDING;}
    return *handle>0 ? 0 : -1;
}

/* ── Lazy virtual pad for the Steam Controller (2026) ───────────────────
 * The Puck stays plugged in while the controller sleeps. Creating the
 * virtual DualSense only while the controller is actually on means the PS5
 * never waits on it (e.g. after rest mode) and a real DualSense keeps
 * working alongside it. */
static int sc2_vda_attach(slot_registry_token_t token, int slot,
                          usb_session_state_t *session) {
    slot_registry_entry_t entry;
    if (slot_registry_snapshot(&g_slots, token, &entry) != SLOT_REGISTRY_OK ||
        entry.state != SLOT_REGISTRY_ACTIVE)
        return 0;
    if(entry.virtual_retiring)return 0;
    if (entry.virtual_ready) return 1;

    user_session_snapshot_t users;
    user_session_snapshot(&g_users, &users);
    if (!users.can_register || session->recovery.pending || power_session_paused(&g_power)) return 0;
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return 0;
    uint64_t ms=(uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
    if(session->last_vda_attempt_ms && ms-session->last_vda_attempt_ms<1000)return 0;
    session->last_vda_attempt_ms=ms;
    if(g_runtime_policy.enable_direct_hid && direct_hid_target()<=0) {
        if(!session->last_bind_check || ms-session->last_bind_check>=5000) {
            session->last_bind_check=ms;
            gp_log("direct HID deferred: need one stable foreground user and confirmed disconnected native pad; no native changes\n");
        }
        return 0; /* no reservation/ioctl: login-screen/native waiting is retryable */
    }
    int bind_ok = 0;
    slot_lifecycle_ops_t ops={.create_virtual=worker_create_virtual};
    int result=slot_lifecycle_attach(&g_slots,token,&ops,NULL,&bind_ok);
    if(result!=0) {
        if(result==SLOT_REGISTRY_BUSY)return 0; /* latch/pending work: no repeated error spam */
        if(result==SLOT_LIFECYCLE_CREATE_SKIPPED) {
            if(!session->vda_skipped_logged) {
                gp_log("slot[%d] SC2 registration not attempted by a precondition; retrying without a latch\n",slot);
                session->vda_skipped_logged=1;
            }
            return 0;
        }
        gp_log("slot[%d] SC2 owned registration unavailable (result=%d); no handle scan\n",slot,result);
        return 0;
    }
    session->vda_skipped_logged = 0;
    session->bind_ok = bind_ok;
    session->last_vdi_ret = -1;
    session->inject_count = 0;
    connection_notice(1,"SteamController-PS5: virtual DualSense ready — press Steam/PS to choose a user");
    return 1;
}

static void sc2_vda_detach(slot_registry_token_t token, int slot,
                           usb_session_state_t *session,
                           sc2_assignment_token_t *assignment_token,
                           const char *why) {
    int result = delete_slot_vda(token, slot, why);
    if (result != SLOT_REGISTRY_OK) {
        gp_log("slot[%d] SC2 virtual pad detach deferred (registry result=%d)\n",
               slot, result);
        return;
    }
    if (session) {
        session->bind_ok = 0;session->bind_attempted=0;session->observed_handle=-1;
        session->queued_ps=0;session->queued_ps_until=0;session->last_bind_check=0;
        session->last_vdi_ret = -1;
        session->inject_count = 0;
    }
    if (assignment_token && *assignment_token) {
        sc2_assignment_release(*assignment_token);
        *assignment_token = 0;
    }
    if (session) session->recovery.pending=0;
    gp_log("slot[%d] SC2 virtual pad removed (%s)\n", slot, why);
}

static int slot_release(slot_registry_token_t token, const char *why) {
    vda_delete_context_t context = { (int)token.index, why };
    int result = slot_lifecycle_release(&g_slots, token, delete_vda_handle,
                                        &context);
    if (result != SLOT_REGISTRY_OK && result != SLOT_REGISTRY_STALE)
        gp_log("slot[%u] release failed (%s), registry result=%d\n",
               token.index, why, result);
    return result;
}

static void retry_releasing_slots(void) {
    for (uint32_t i = 0; i < MAX_SLOTS; i++) {
        slot_registry_entry_t entry;
        if(slot_registry_snapshot_index(&g_slots,i,&entry)!=SLOT_REGISTRY_OK)continue;
        if (entry.state == SLOT_REGISTRY_RELEASING)
            slot_release(entry.token, "deferred VDA cleanup retry");
        else if(entry.state==SLOT_REGISTRY_ACTIVE && entry.virtual_retiring)
            delete_slot_vda(entry.token,(int)i,"cancelled pending cleanup retry");
    }
}

/* ── USB HID thread ───────────────────────────────────────────────────── */
/* Single-session: receives slot+path+vid+pid, runs until disconnect, then exits.
 * Manager thread handles re-detection after exit. */

typedef struct {
    slot_registry_token_t slot_token;
    sc2_assignment_token_t assignment_token;
    int bind_ok;
} usb_thread_arg_t;

static void usb_worker_mark_done(slot_registry_token_t token) {
    if (token.index >= MAX_SLOTS) return;
    pthread_mutex_lock(&g_usb_workers_lock);
    usb_worker_record_t *record = &g_usb_workers[token.index];
    if (record->started &&
        record->token.generation == token.generation) {
        record->done = 1;
        pthread_cond_broadcast(&g_usb_workers_changed);
    }
    pthread_mutex_unlock(&g_usb_workers_lock);
}

static void reap_finished_usb_workers(void) {
    for (uint32_t i = 0; i < MAX_SLOTS; i++) {
        pthread_t thread;
        slot_registry_token_t token;
        pthread_mutex_lock(&g_usb_workers_lock);
        usb_worker_record_t *record = &g_usb_workers[i];
        int ready = record->started && record->done;
        if (ready) { thread = record->thread; token = record->token; }
        pthread_mutex_unlock(&g_usb_workers_lock);
        if (!ready) continue;
        int result = pthread_join(thread, NULL);
        if (result != 0) {
            gp_log("manager: completed USB worker join failed slot[%u] error=%d\n",
                   i, result);
            continue;
        }
        pthread_mutex_lock(&g_usb_workers_lock);
        record = &g_usb_workers[i];
        if (record->started && record->done &&
            record->token.generation == token.generation) {
            record->started = 0;
            record->done = 0;
        }
        pthread_mutex_unlock(&g_usb_workers_lock);
    }
}

static int join_all_usb_workers(void) {
    for (;;) {
        pthread_t threads[MAX_SLOTS];
        slot_registry_token_t tokens[MAX_SLOTS];
        uint32_t indices[MAX_SLOTS];
        uint32_t count = 0;

        pthread_mutex_lock(&g_usb_workers_lock);
        for (;;) {
            int pending = 0;
            for (uint32_t i = 0; i < MAX_SLOTS; i++)
                if (g_usb_workers[i].started && !g_usb_workers[i].done)
                    pending = 1;
            if (!pending) break;
            pthread_cond_wait(&g_usb_workers_changed, &g_usb_workers_lock);
        }
        for (uint32_t i = 0; i < MAX_SLOTS; i++) {
            if (!g_usb_workers[i].started) continue;
            threads[count] = g_usb_workers[i].thread;
            tokens[count] = g_usb_workers[i].token;
            indices[count++] = i;
        }
        pthread_mutex_unlock(&g_usb_workers_lock);

        if (count == 0) return 0;
        for (uint32_t i = 0; i < count; i++) {
            int result = pthread_join(threads[i], NULL);
            if (result != 0) {
                gp_log("shutdown: USB worker join failed slot[%u] generation=%u error=%d\n",
                       indices[i], tokens[i].generation, result);
                return -1;
            }
        }
        pthread_mutex_lock(&g_usb_workers_lock);
        for (uint32_t i = 0; i < count; i++) {
            usb_worker_record_t *record = &g_usb_workers[indices[i]];
            if (record->started &&
                record->token.generation == tokens[i].generation) {
                record->started = 0;
                record->done = 0;
            }
        }
        pthread_mutex_unlock(&g_usb_workers_lock);
    }
}

static int usb_platform_open(const char *path, int flags, void *context) {
    (void)context;
    return open(path, flags);
}

static int usb_platform_init_fs(int fd, void *configuration, void *context) {
    (void)context;
    return ioctl(fd, USB_FS_INIT, configuration);
}

static int usb_platform_open_endpoint(int fd, void *configuration,
                                      void *context) {
    (void)context;
    return ioctl(fd, USB_FS_OPEN, configuration);
}

static int usb_platform_start_transfer(int fd, void *configuration,
                                       void *context) {
    (void)context;
    return ioctl(fd, USB_FS_START, configuration);
}

static int usb_platform_complete_transfer(int fd, void *configuration,
                                          uint8_t *completed_endpoint_index,
                                          void *context) {
    (void)context;
    if (!completed_endpoint_index) {
        errno = EINVAL;
        return -1;
    }
    int result = ioctl(fd, USB_FS_COMPLETE, configuration);
    if (result == 0)
        *completed_endpoint_index =
            ((struct usb_fs_complete *)configuration)->ep_index;
    return result;
}

static int usb_platform_stop_transfer(int fd, uint8_t endpoint_index,
                                      void *context) {
    (void)context;
    struct usb_fs_stop stop;
    memset(&stop, 0, sizeof(stop));
    stop.ep_index = endpoint_index;
    return ioctl(fd, USB_FS_STOP, &stop);
}

static int usb_platform_close_endpoint(int fd, uint8_t endpoint_index,
                                       void *context) {
    (void)context;
    struct usb_fs_close close_endpoint;
    memset(&close_endpoint, 0, sizeof(close_endpoint));
    close_endpoint.ep_index = endpoint_index;
    return ioctl(fd, USB_FS_CLOSE, &close_endpoint);
}

static int usb_platform_uninit_fs(int fd, void *context) {
    (void)context;
    struct usb_fs_uninit uninit;
    memset(&uninit, 0, sizeof(uninit));
    return ioctl(fd, USB_FS_UNINIT, &uninit);
}

static int usb_platform_close_fd(int fd, void *context) {
    (void)context;
    return close(fd);
}

static const usb_session_ops_t g_usb_session_ops = {
    .open_device = usb_platform_open,
    .init_fs = usb_platform_init_fs,
    .open_endpoint = usb_platform_open_endpoint,
    .start_transfer = usb_platform_start_transfer,
    .complete_transfer = usb_platform_complete_transfer,
    .resources = {
        .stop_transfer = usb_platform_stop_transfer,
        .close_endpoint = usb_platform_close_endpoint,
        .uninit_fs = usb_platform_uninit_fs,
        .close_fd = usb_platform_close_fd
    }
};

static int detach_sc2_interface_checked(int fd, uint16_t vid, uint16_t pid,
                                        const sc2_ep_map_t *map,
                                        uint8_t interface_number) {
    if (fd < 0 || !steam_usb_detach_interface_allowed(
                      vid, pid, map, interface_number)) {
        errno = EPERM;
        return -1;
    }
    int interface_arg = (int)interface_number;
    return ioctl(fd, USB_IFACE_DRIVER_DETACH, &interface_arg);
}

static int detach_sc2_map_interfaces(int fd, uint16_t vid, uint16_t pid,
                                     const sc2_ep_map_t *map) {
    uint8_t interfaces[STEAM_USB_MAX_INTERFACES];
    int count = steam_usb_collect_detach_interfaces(
        vid, pid, map, interfaces, STEAM_USB_MAX_INTERFACES);
    if (count <= 0) {
        errno = EPERM;
        return -1;
    }
    for (int i = 0; i < count; ++i) {
        if (detach_sc2_interface_checked(fd, vid, pid, map, interfaces[i]) != 0) {
            int error = errno;
            gp_log("USB detach refused/failed for Steam interface %u (errno=%d)\n",
                   interfaces[i], error);
            errno = error;
            return -1;
        }
    }
    return count;
}

static int arm_input_transfer(usb_resources_t *resources,struct usb_fs_endpoint *eps,
                               uint8_t *buf,void **buffers,uint32_t *lengths) {
    if(resources->retired_transfers&1u)return -1;
    if((resources->active_transfers|resources->completed_transfers)&1u)return 0;
    memset(buf,0,64);buffers[0]=buf;lengths[0]=64;
    eps[0].ppBuffer=buffers;eps[0].pLength=lengths;eps[0].nFrames=1;
    eps[0].aFrames=0;eps[0].status=0;
    struct usb_fs_start start={.ep_index=0};
    return usb_session_start_transfer(resources,&g_usb_session_ops,0,&start,NULL);
}

static void *usb_hid_thread(void *arg) {
    usb_thread_arg_t *targ = (usb_thread_arg_t *)arg;
    slot_registry_token_t slot_token = targ->slot_token;
    sc2_assignment_token_t assignment_token = targ->assignment_token;
    usb_session_state_t session;
    memset(&session, 0, sizeof(session));
    session.bind_ok = targ->bind_ok;
    session.last_vdi_ret = -1;
    sc2_input_state_reset(&session.sc2_input);
    free(targ);

    slot_registry_entry_t slot_entry;
    if (slot_registry_snapshot(&g_slots, slot_token, &slot_entry) != SLOT_REGISTRY_OK) {
        sc2_haptic_session_abandon(slot_token);
        sc2_assignment_release(assignment_token);
        usb_worker_mark_done(slot_token);
        return NULL;
    }
    int slot = (int)slot_token.index;
    char dev_path[SLOT_REGISTRY_ID_MAX];
    memcpy(dev_path, slot_entry.identity, sizeof(dev_path));
    dev_path[sizeof(dev_path) - 1] = '\0';
    uint16_t vid = slot_entry.vendor_id, pid = slot_entry.product_id;

    struct usb_fs_endpoint eps[2 + SC2_HAP_MAX_OUT];
    struct usb_fs_endpoint sc2_eps[SC2_MAX_EPS];
    memset(eps, 0, sizeof(eps));
    memset(sc2_eps, 0, sizeof(sc2_eps));
    sc2_ep_map_t sc2_map; memset(&sc2_map, 0, sizeof(sc2_map));
    int sc2_n_out = 0;
    struct usb_fs_init     init;
    struct usb_fs_open     fs_open;
    struct usb_fs_start    start;
    struct usb_fs_complete complete;
    uint8_t  buf[64] = {0};
    void    *buffers[1]; uint32_t lengths[1];
    int fd = -1, out_opened = 0, sc2_iface = 0, owns_session = 0;
    int haptics_ready = 0;
    usb_resources_t usb_resources;
    usb_resources_init(&usb_resources);
    int usb_ready_notified = 0, watchdog_expired = 0, streaming_started = 0;

    diagnostics_usb_begin(slot_token,dev_path,vid,pid);
    gp_log("slot[%d] USB thread: %s VID=0x%04x PID=0x%04x\n",
           slot, dev_path, vid, pid);

    /* The registry is not a trust boundary: reject stale/corrupt identities
     * before opening a device or issuing any USB ioctl. */
    if (!steam_usb_is_sc2_device(vid, pid)) {
        gp_log("slot[%d] refusing unsupported USB identity VID=0x%04x PID=0x%04x\n",
               slot, vid, pid);
        goto exit_slot;
    }

    /* ── Steam Controller 2026 (Puck / cable) ──────────────────────────── */
    if (pid == PID_SC2_PUCK || pid == PID_SC2_WIRED) {
        int is_puck = (pid == PID_SC2_PUCK);
        diagnostics_usb_stage(slot_token,"open USB device",0);
        if (usb_session_open(&usb_resources, &g_usb_session_ops, dev_path,
                             O_RDWR, NULL) != 0) {
            gp_log("slot[%d] SC2 open fail errno=%d\n", slot, errno);
            goto exit_slot;
        }
        fd = usb_resources.fd;

        /* A USB path can be reused between the manager probe and worker open.
         * Trust the identity of this live descriptor, before claiming drivers. */
        uint16_t actual_vid=0, actual_pid=0;
        diagnostics_usb_stage(slot_token,"revalidate opened USB identity",0);
        if (!get_vid_pid(fd, dev_path, &actual_vid, &actual_pid) ||
            !steam_usb_identity_matches(vid, pid, actual_vid, actual_pid)) {
            diagnostics_usb_stage(slot_token,NULL,ENODEV);
            gp_log("slot[%d] opened USB identity changed or unreadable; refusing interface detach\n",slot);
            goto exit_slot;
        }

        uint8_t addrs[SC2_MAX_EPS];
        diagnostics_usb_stage(slot_token,"validate USB configuration",0);
        int map_status = sc2_ep_map(fd, is_puck, &sc2_map);
        int n_eps = 0;
        if (map_status == SC2_USB_MAP_UNAVAILABLE) {
            diagnostics_usb_stage(slot_token,NULL,ENOTSUP);
            gp_log("slot[%d] SC2 config descriptor unavailable; refusing endpoint scan\n", slot);
            goto exit_slot;
        } else if (map_status == SC2_USB_MAP_DEVICE_GONE) {
            gp_log("slot[%d] SC2 device disappeared during config read\n", slot);
            goto exit_slot;
        } else if (map_status < 0) {
            diagnostics_usb_stage(slot_token,NULL,EPROTO);
            gp_log("slot[%d] SC2 config descriptor invalid; refusing endpoint scan\n", slot);
            goto exit_slot;
        } else {
            n_eps = sc2_collect_in_eps(&sc2_map, addrs, SC2_MAX_EPS);
            if (n_eps <= 0) {
                diagnostics_usb_stage(slot_token,NULL,EPROTO);
                gp_log("slot[%d] SC2 config has no eligible HID IN endpoints\n", slot);
                goto exit_slot;
            }
        }

        diagnostics_usb_stage(slot_token,"claim validated Steam interfaces",0);
        if (detach_sc2_map_interfaces(fd, vid, pid, &sc2_map) < 0) {
            gp_log("slot[%d] SC2 descriptor-mapped interface detach failed errno=%d\n",
                   slot, errno);
            goto exit_slot;
        }
        usleep(120000);

        diagnostics_usb_stage(slot_token,"initialize USBFS discovery",0);
        memset(sc2_eps,0,sizeof(sc2_eps)); memset(&init,0,sizeof(init));
        init.pEndpoints=sc2_eps; init.ep_index_max=SC2_MAX_EPS;
        if (usb_session_init_fs(&usb_resources, &g_usb_session_ops,
                                &init, NULL)!=0){
            gp_log("slot[%d] SC2 FS_INIT fail errno=%d\n",slot,errno);
            goto exit_slot;
        }

        diagnostics_usb_stage(slot_token,"wait for validated Steam input",0);
        /* Wait for the controller to wake / pick the puck slot it's paired to */
        int active = 0, told = 0;
        while (!runtime_is_stopping() && !power_session_paused(&g_power)) {
            active=sc2_find_active_ep(fd,&usb_resources,&g_usb_session_ops,NULL,
                sc2_eps,addrs,n_eps,2000,runtime_cancel_requested,NULL);
            if(active!=0)break;
            if(!told){gp_log("slot[%d] Puck idle — waiting for controller input\n",slot);told=1;}
            if(usb_resources.active_transfers || usb_resources.opened_endpoints)break;
            if(usb_session_uninit_fs(&usb_resources,&g_usb_session_ops,NULL)!=0 ||
               usb_session_init_fs(&usb_resources,&g_usb_session_ops,&init,NULL)!=0)goto exit_slot;
        }
        if (usb_resources.opened_endpoints != 0 ||
            usb_resources.active_transfers != 0) {
            gp_log("slot[%d] SC2 scan cleanup incomplete (opened=0x%x active=0x%x); retrying through session cleanup\n",
                   slot, usb_resources.opened_endpoints,
                   usb_resources.active_transfers);
            goto exit_slot;
        }
        if (usb_session_uninit_fs(&usb_resources, &g_usb_session_ops,
                                  NULL)!=0) {
            gp_log("slot[%d] SC2 scan FS_UNINIT fail errno=%d\n",slot,errno);
            goto exit_slot;
        }
        if (active < 0) {
            if (active == -ENXIO)
                gp_log("slot[%d] SC2 puck removed\n", slot);
            else
                gp_log("slot[%d] SC2 endpoint scan failed (%d)\n", slot,
                       active);
            goto exit_slot;
        }
        if (runtime_is_stopping() || power_session_paused(&g_power)) goto exit_slot;
        /* Discovery must not own the single active Steam/feedback lease.
         * An idle Puck can wait while a validated wired session is active. */
        if (!sc2_haptic_session_claim(slot_token)) {
            gp_log("slot[%d] validated controller waits for the active Steam session\n", slot);
            goto exit_slot;
        }
        owns_session = 1;
        if (!sc2_pause_is_active()) sc2_vda_attach(slot_token, slot, &session);
        ds_handoff_sc2_session(!sc2_pause_is_active());

        diagnostics_usb_stage(slot_token,"initialize streaming USBFS",0);
        /* Re-init with the single active endpoint at index 0 for the main loop */
        memset(eps,0,sizeof(eps)); memset(&init,0,sizeof(init));
        init.pEndpoints=eps; init.ep_index_max=2 + SC2_HAP_MAX_OUT;
        if (usb_session_init_fs(&usb_resources, &g_usb_session_ops,
                                &init, NULL)!=0) goto exit_slot;
        memset(&fs_open,0,sizeof(fs_open));
        fs_open.ep_index=0; fs_open.ep_no=(uint8_t)active;
        fs_open.max_bufsize=64; fs_open.max_frames=1;
        if (usb_session_open_endpoint(&usb_resources, &g_usb_session_ops,
                                      0, &fs_open, NULL)!=0){
            gp_log("slot[%d] SC2 IN 0x%02x fail errno=%d\n",slot,active,errno);
            goto uninit_exit;
        }
        buffers[0]=buf; lengths[0]=64;
        eps[0].ppBuffer=buffers; eps[0].pLength=lengths; eps[0].nFrames=1;
        eps[0].timeout=200; /* finite timeout lets this USB owner observe shutdown */
        eps[0].flags=USB_FS_FLAG_SINGLE_SHORT_OK|USB_FS_FLAG_MULTI_SHORT_OK;

        /* Haptics: use the OUT endpoint that belongs to the SAME interface as
         * the active IN, read from the descriptor (not guessed). Other slot
         * interfaces' OUTs are opened too, for the broadcast test method. */
        {
            int k = sc2_iface_of_in(&sc2_map, (uint8_t)active);
            uint8_t own_out = 0;
            if (k < 0) {
                gp_log("slot[%d] active endpoint 0x%02x is absent from the validated map\n",
                       slot, active);
                goto exit_slot;
            }
            sc2_iface = sc2_map.it[k].iface;
            own_out = sc2_map.it[k].out_ep;
            out_opened = 0;
            if (own_out) {
                memset(&fs_open,0,sizeof(fs_open));
                fs_open.ep_index=1; fs_open.ep_no=own_out;
                fs_open.max_bufsize=64; fs_open.max_frames=1;
                out_opened = (usb_session_open_endpoint(&usb_resources,
                    &g_usb_session_ops, 1, &fs_open, NULL)==0) ? 1 : 0;
            }
            gp_log("slot[%d] SC2 haptics: active IN 0x%02x → iface %d, own OUT 0x%02x\n",
                   slot, active, sc2_iface, own_out);
            if (own_out) gp_log("slot[%d] SC2 haptics: OUT 0x%02x %s\n", slot, own_out,
                                out_opened ? "opened" : "failed to open");
            sc2_n_out = 0;
            for (int j = 0; j < sc2_map.n && sc2_n_out < SC2_HAP_MAX_OUT; j++) {
                uint8_t o = sc2_map.it[j].out_ep;
                if (!o || o == own_out) continue;
                if (is_puck && (sc2_map.it[j].iface < 2 || sc2_map.it[j].iface > 5)) continue;  /* skip pogo pin iface */
                memset(&fs_open,0,sizeof(fs_open));
                fs_open.ep_index=(uint8_t)(2 + sc2_n_out); fs_open.ep_no=o;
                fs_open.max_bufsize=64; fs_open.max_frames=1;
                if (usb_session_open_endpoint(&usb_resources,
                    &g_usb_session_ops, (uint8_t)(2 + sc2_n_out),
                    &fs_open, NULL)==0) {
                    sc2_n_out++;
                    gp_log("slot[%d] SC2 haptics: extra OUT 0x%02x (iface %d) for broadcast test\n",
                           slot, o, sc2_map.it[j].iface);
                }
            }
            diagnostics_usb_endpoints(slot_token,sc2_iface,active,out_opened?own_out:-1);
            connection_notice(2,"SteamController-PS5: %s detected (%04x:%04x)",is_puck?"Valve Puck":"USB-C",vid,pid);
            sc2_status_set_haptics(1, out_opened ? own_out : -1);
            haptics_ready = 1;
        }
        goto main_loop;
    }

    /* The SC2 branch above is the only supported USB runtime path. */
    goto exit_slot;

main_loop: ;
    diagnostics_usb_stage(slot_token,"streaming",0);
    streaming_started=1;
    int hs_state = (pid==PID_XBOX || pid==PID_STEAM_WIRED || pid==PID_SC2_PUCK || pid==PID_SC2_WIRED) ? HS_STREAMING : HS_WAIT_81_01;
    int sc2_link = 1;
    /* DualSense took back over after a hand-off: the Steam Controller is
     * parked (no virtual pad, hooks see it as off) until its Steam button is
     * pressed and released, or it's turned off and on. Stage: 0 wait for the
     * Steam button to be up, 1 wait for a press, 2 wait for its release. */
    int sc2_parked = 0, sc2_park_stage = 0, sc2_pause_seen = sc2_pause_is_active();
    uint64_t sc2_link_grace_until = 0;
    uint32_t steam_pkts = 0;
    uint8_t nintendo_seq = 1;

    struct timespec input_now;
    if (clock_gettime(CLOCK_MONOTONIC, &input_now) != 0) goto reinit;
    usb_input_watchdog_t input_watchdog;
    usb_input_watchdog_init(&input_watchdog, (uint64_t)input_now.tv_sec * 1000u + (uint64_t)input_now.tv_nsec / 1000000u);
    while (!runtime_is_stopping() && !power_session_paused(&g_power)) {
        pending_vda_poll(sc2_link && !sc2_parked && !game_hooks_input_active());
        int remote_poll_allowed = sc2_link && !sc2_parked && !sc2_pause_is_active();
        runtime_remote_setting_stop_if_inactive(remote_poll_allowed,
            &session.remote_active, sc2_haptic_rumble_set);
        if (remote_poll_allowed)
            poll_remote_rumble(slot_token, &session, slot);
        if (clock_gettime(CLOCK_MONOTONIC, &input_now) != 0) goto reinit;
        uint64_t loop_ms = (uint64_t)input_now.tv_sec * 1000u +
                           (uint64_t)input_now.tv_nsec / 1000000u;
        if ((!sc2_link_grace_until || loop_ms >= sc2_link_grace_until) &&
            usb_input_watchdog_expired(&input_watchdog, loop_ms, 500)) {
            watchdog_expired=1;
            diagnostics_usb_snapshot(slot_token,&usb_resources,1);
            diagnostics_usb_stage(slot_token,"input watchdog expired",ETIMEDOUT);
            gp_log("slot[%d] validated input expired; neutralizing and closing the session\n", slot);
            goto reinit;
        }
        if (usb_resources_any_retired(&usb_resources)) {
            if (!(usb_resources.retired_transfers & 1u))
                gp_log("slot[%d] haptic OUT endpoint retired; restarting the owned session\n",slot);
            goto reinit;
        }
        if (!(usb_resources.active_transfers & 1u) && !(usb_resources.completed_transfers & 1u)) {
            memset(buf,0,64);buffers[0]=buf;lengths[0]=64;
            eps[0].ppBuffer=buffers;eps[0].pLength=lengths;eps[0].nFrames=1;
            eps[0].aFrames=0;eps[0].status=0;
            memset(&start,0,sizeof(start));start.ep_index=0;
            if(usb_session_start_transfer(&usb_resources,&g_usb_session_ops,0,&start,NULL)!=0) {
                gp_log("slot[%d] IN START %s errno=%d; owned cleanup\n",slot,usb_session_error_name(errno),errno);
                goto reinit;
            }
        }
        int ok=0, cerr=0, cw=0;
        for(cw=0;cw<1000 && !runtime_is_stopping() && !power_session_paused(&g_power);cw++){
            if(clock_gettime(CLOCK_MONOTONIC,&input_now)!=0)goto reinit;
            uint64_t poll_ms=(uint64_t)input_now.tv_sec*1000u+(uint64_t)input_now.tv_nsec/1000000u;
            if((!sc2_link_grace_until || poll_ms>=sc2_link_grace_until) &&
               usb_input_watchdog_expired(&input_watchdog,poll_ms,500)){
                watchdog_expired=1;diagnostics_usb_stage(slot_token,"input watchdog expired",ETIMEDOUT);goto reinit;
            }
            memset(&complete,0,sizeof(complete));
            uint8_t completed_endpoint = UINT8_MAX;
            int complete_result = usb_session_complete_transfer(
                &usb_resources, &g_usb_session_ops, 0, &complete,
                &completed_endpoint, NULL);
            if(complete_result == USB_SESSION_OK && completed_endpoint == 0){
                ok=1;break;
            }
            if(complete_result == USB_SESSION_COMPLETED_OTHER || complete_result == USB_SESSION_CANCELLED_COMPLETION) continue;
            cerr=errno;
            if(cerr==ENXIO||cerr==ENOTTY){gp_log("slot[%d] COMPLETE errno=%d — gone\n",slot,cerr);goto reinit;}
            if(cerr!=EBUSY && cerr!=EAGAIN && cerr!=EWOULDBLOCK && cerr!=ETIMEDOUT) break;
            usleep(500);
        }
        if (runtime_is_stopping() || power_session_paused(&g_power)) goto reinit;
        if(!ok){
            gp_log("slot[%d] IN COMPLETE %s errno=%d; cancel and neutralize\n",slot,usb_session_error_name(cerr?cerr:ETIMEDOUT),cerr);
            goto reinit;
        }
        if (!usb_completed_frame_valid(&eps[0], sizeof(buf))) {
            usb_session_note_error(&usb_resources,EPROTO);
            diagnostics_usb_input(slot_token,0,0,0,0);
            diagnostics_usb_snapshot(slot_token,&usb_resources,0);
            continue;
        }

        uint32_t len = lengths[0];
        steam_report_t validated;
        int report_valid=steam_report_decode(buf,len,&validated)==1 && validated.kind==STEAM_REPORT_INPUT;
        if (report_valid) {
            if (clock_gettime(CLOCK_MONOTONIC, &input_now) != 0) goto reinit;
            usb_input_watchdog_refresh(&input_watchdog,
                (uint64_t)input_now.tv_sec * 1000u + (uint64_t)input_now.tv_nsec / 1000000u);
        }

        diagnostics_usb_input(slot_token,len,len?buf[0]:0,
            (uint64_t)input_now.tv_sec*1000u+(uint64_t)input_now.tv_nsec/1000000u,
            report_valid);
        diagnostics_usb_snapshot(slot_token,&usb_resources,0);
        ScePadData pad; memset(&pad,0,sizeof(pad)); pad.quat.w=1.0f; pad.accel.y=1.0f;
        int injected = 0;

        if (pid == PID_XBOX) {
            injected = xbox_handle_packet(&usb_resources, &g_usb_session_ops,
                                          eps, buf, len, &pad);
        } else if (pid == PID_SC2_PUCK || pid == PID_SC2_WIRED) {
            int was = sc2_link;
            injected = sc2_handle_packet(buf, len, &pad, &sc2_link,
                                         &session.sc2_input);
            int paused_now = sc2_pause_is_active();
            if (paused_now != sc2_pause_seen) {             /* paused or resumed (hold … 5 s) */
                sc2_pause_seen = paused_now;
                if (paused_now) ds_handoff_sc2_session(0);
                else if (sc2_link && !sc2_parked) ds_handoff_sc2_session(1);
            }
            if (!was && sc2_link) {   /* woke up */
                sc2_parked = 0; sc2_link_grace_until = 0;
                ds_handoff_sc2_session(!sc2_pause_is_active());
                gp_log("slot[%d] controller link restored within grace\n", slot);
            }

            /* DualSense came back after a hand-off: it takes over. Ask the Steam
             * Controller to power off, and park it whether or not it does. */
            if (ds_handoff_take_release() && !sc2_parked && !sc2_pause_is_active()) {
                sc2_parked = 1; sc2_park_stage = 0;
                sc2_power_off(fd, sc2_iface);
                notify("Puckbridge: DualSense in control. Press the Steam button to switch back.");
            }
            user_session_snapshot_t users;
            user_session_snapshot(&g_users,&users);
            uint64_t recovery_ms=(uint64_t)input_now.tv_sec*1000u+(uint64_t)input_now.tv_nsec/1000000u;
            int eligible=sc2_link && !sc2_pause_is_active() && !sc2_parked && !game_hooks_input_active();
            if(users.logout_epoch!=session.recovery.epoch || !session.last_vda_attempt_ms ||
               recovery_ms-session.last_vda_attempt_ms>=1000) {
                unsigned before=session.recovery.recovered;
                slot_lifecycle_ops_t recovery_ops={.create_virtual=worker_create_virtual,.delete_virtual=delete_vda_handle};
                vda_delete_context_t recovery_context={slot,"confirmed user-session transition"};
                /* Keep logout cleanup eligible, but wait before reserving a new
                 * registration if native/user safety is not established. */
                if(g_runtime_policy.enable_direct_hid && direct_hid_target()<=0)users.can_register=0;
                int recovery_result=slot_lifecycle_recover(&g_slots,slot_token,&session.recovery,&users,
                    eligible,&recovery_ops,&recovery_context);
                if(session.recovery.pending)session.last_vda_attempt_ms=recovery_ms;
                if(session.recovery.recovered!=before) {
                    session.bind_ok=0;session.bind_attempted=0;session.observed_handle=-1;session.last_bind_check=0;session.last_vdi_ret=-1;session.inject_count=0;
                    connection_notice(3,"SteamController-PS5: user-session recovery ready — choose a user with Steam/PS");
                }
                if(recovery_result<0 && recovery_result!=SLOT_REGISTRY_BUSY &&
                   recovery_result!=SLOT_LIFECYCLE_CREATE_SKIPPED)
                    gp_log("slot[%d] user recovery deferred result=%d; retaining owned device\n",slot,recovery_result);
            }
            slot_registry_entry_t diagnostic_slot;
            if(slot_registry_snapshot(&g_slots,slot_token,&diagnostic_slot)==0)
                diagnostics_virtual(slot_token,&diagnostic_slot,&users,&session.recovery);
            if (sc2_pause_is_active() || sc2_parked) {
                /* Paused (hold … 5 s) or the DualSense is in control: release
                 * everything and remove the virtual pad; the hooks see it as
                 * off. Reports are still read to catch the resume / Steam button. */
                game_hooks_feed(NULL, 0);
                if(arm_input_transfer(&usb_resources,eps,buf,buffers,lengths)!=0)goto reinit;
                sc2_haptic_service(slot_token, &usb_resources,
                    &g_usb_session_ops, eps, out_opened, sc2_iface, sc2_n_out);
                sc2_gyro_service(fd, sc2_iface);
                if (slot_virtual_ready(slot_token)) {
                    ScePadData rel; memset(&rel, 0, sizeof(rel));
                    rel.leftStick.x = rel.leftStick.y = rel.rightStick.x = rel.rightStick.y = 128;
                    rel.connected = 1; rel.quat.w = 1.0f; rel.accel.y = 1.0f;
                    inject_pad(slot_token, slot, &session, &rel); /* release everything first */
                    sc2_link_grace_until = 0;
                    sc2_vda_detach(slot_token, slot, &session, &assignment_token,
                                   sc2_pause_is_active() ? "paused" : "DualSense in control");
                }
                if (was && !sc2_link) ds_handoff_sc2_session(0);   /* it did power off */
                sc2_status_snapshot_t status;
                sc2_status_snapshot(&status);
                int steam = sc2_link && (status.live_inputs & (1u << IN_STEAM)) != 0;
                if (sc2_pause_is_active()) ;                    /* only the … hold resumes */
                else if (sc2_park_stage == 0 && !steam) sc2_park_stage = 1;
                else if (sc2_park_stage == 1 &&  steam) sc2_park_stage = 2;
                else if (sc2_park_stage == 2 && !steam) {
                    sc2_parked = 0;
                    ds_handoff_sc2_session(1);                  /* hand-off armed again */
                    gp_log("slot[%d] Steam button: Steam Controller takes control back\n", slot);
                }
                injected = 0;
            } else {
                /* Only real input reports reach the game. Battery/status and
                 * lizard-mode reports leave `pad` zeroed, which reads as a stick
                 * pushed fully up-left. On disconnect nothing is fed and the
                 * bridge is disabled (conn = 0), so native input resumes. */
                /* Only hand off once the Steam Controller really works on its own:
                 * its virtual pad is bound to the user and input is going in. In a
                 * game with merged input it plays through the DualSense, so never. */
                if (injected && sc2_link && sc2_pad_in_use(&pad) &&
                    slot_virtual_ready(slot_token) && session.bind_ok &&
                    session.last_vdi_ret == 0 && !game_hooks_input_active())
                    ds_handoff_sc2_used();
                if (injected) game_hooks_feed(&pad, sc2_link);
                else if (!sc2_link) game_hooks_feed(NULL, 0);
                if(arm_input_transfer(&usb_resources,eps,buf,buffers,lengths)!=0)goto reinit;
                sc2_haptic_service(slot_token, &usb_resources,
                    &g_usb_session_ops, eps, out_opened, sc2_iface, sc2_n_out);
                sc2_gyro_service(fd, sc2_iface);
                if (was && !sc2_link) {
                    ScePadData lost; memset(&lost, 0, sizeof(lost));
                    lost.leftStick.x = lost.leftStick.y = 128;
                    lost.rightStick.x = lost.rightStick.y = 128;
                    lost.connected = 1; lost.quat.w = 1.0f; lost.accel.y = 1.0f;
                    ds_handoff_sc2_session(0);
                    inject_pad(slot_token, slot, &session, &lost); /* neutralize, keep pad */
                    sc2_link_grace_until = recovery_ms + SC2_LINK_GRACE_MS;
                    gp_log("slot[%d] controller link lost; holding owned virtual pad for %u ms\n",
                           slot, (unsigned)SC2_LINK_GRACE_MS);
                    injected = 0;
                }
                if (sc2_link_grace_until && !sc2_link && recovery_ms >= sc2_link_grace_until) {
                    sc2_vda_detach(slot_token, slot, &session, &assignment_token,
                                   "controller asleep / out of range");
                    connection_notice(4,"SteamController-PS5: controller asleep or disconnected");
                    sc2_link_grace_until = 0;
                    injected = 0;
                }
                /* In a hooked game the Steam Controller is merged straight into the
                 * player's controller reads, so the virtual pad is removed there
                 * (it would only take rumble away from the DualSense). It comes
                 * back for the home screen and games that couldn't be hooked. */
                if (game_hooks_input_active()) {
                    if (slot_virtual_ready(slot_token))
                        sc2_vda_detach(slot_token, slot, &session, &assignment_token,
                                       "game uses merged input");
                    injected = 0;
                } else if (sc2_link && !slot_virtual_ready(slot_token))
                    sc2_vda_attach(slot_token, slot, &session);
            }
        } else if (pid == PID_STEAM_WIRED) {
            injected = steam_handle_packet(buf, len, &pad, &session.steam_input);
            if ((++steam_pkts % 1250u) == 0) steam_keepalive(fd);   /* ~every 5s */
        } else {
            injected = nintendo_handle_packet(&usb_resources,
                &g_usb_session_ops, eps, buf, len, &hs_state, &nintendo_seq,
                &pad);
        }

        if (injected > 0) {
            if (!usb_ready_notified) {
                connection_notice(1,"SteamController-PS5: input active — Steam/PS selects the console user");
                usb_ready_notified = 1;
            }
            /* Button activity releases our serialization gate only; it does
             * not prove an account assignment performed by the PS5 UI. */
            if (pad.buttons != 0 &&
                slot_registry_mark_confirmed(&g_slots, slot_token) == 1) {
                if (assignment_token) sc2_assignment_release(assignment_token);
                assignment_token = 0;
                gp_log("slot[%d] button activity seen; account binding remains console-controlled\n", slot);
            }
            inject_pad(slot_token, slot, &session, &pad);
        }
    }

reinit:
    if (usb_ready_notified) { connection_notice(4,"SteamController-PS5: USB connection lost — waiting for reconnection"); usb_ready_notified=0; }
    goto cleanup_usb;
uninit_exit:
cleanup_usb:
exit_slot:
    if(!runtime_is_stopping() && !power_session_paused(&g_power)) {
        if(!watchdog_expired)diagnostics_usb_stage(slot_token,NULL,errno?errno:EIO);
        if(!streaming_started)connection_notice(0,"SteamController-PS5: initialization failed (%04x:%04x) — download diagnostics",vid,pid);
    }
    diagnostics_usb_snapshot(slot_token,&usb_resources,watchdog_expired);
    /* Clear shared Steam state only while this generation still owns it.
     * An idle scanner must never neutralize another active controller. */
    if (owns_session && sc2_haptic_session_is_owner(slot_token))
        runtime_remote_setting_stop(&session.remote_active,
                                    sc2_haptic_rumble_set);
    else session.remote_active = 0;
    if (owns_session && sc2_haptic_session_is_owner(slot_token)) {
        game_hooks_feed(NULL, 0);
        sc2_status_set_input(0, 0); sc2_status_set_haptics(0, -1);
        sc2_menu_request_close(); sc2_gyro_reset(); sc2_battery_reset();
        ds_handoff_sc2_session(0);
        slot_registry_entry_t owned;
        if (slot_registry_snapshot(&g_slots, slot_token, &owned) == SLOT_REGISTRY_OK && owned.virtual_ready)
            (void)neutralize_vda_handle(owned.virtual_handle);
        (void)sc2_haptic_session_release(slot_token, haptics_ready ? &usb_resources : NULL,
            &g_usb_session_ops, eps, out_opened, sc2_iface, sc2_n_out);
    }
    sc2_haptic_session_abandon(slot_token);
    if (usb_resources.fd >= 0) {
        int cleanup_result = usb_session_cleanup(&usb_resources, &g_usb_session_ops, NULL);
        if (cleanup_result != 0) diagnostics_usb_stage(slot_token,"USB cleanup reported failure",cleanup_result);
        if (cleanup_result != 0) gp_log("slot[%d] USB resource cleanup reported %d\n", slot, cleanup_result);
    }
    fd = -1;
    gp_log("slot[%d] USB thread exiting — freeing slot\n", slot);
    sc2_assignment_release(assignment_token);
    sc2_input_state_reset(&session.sc2_input);
    int released=slot_release(slot_token, "USB reader exit");
    slot_registry_entry_t final_slot={0};
    if(slot_registry_snapshot(&g_slots,slot_token,&final_slot)!=0)final_slot.state=SLOT_REGISTRY_FREE;
    user_session_snapshot_t final_users;user_session_snapshot(&g_users,&final_users);
    diagnostics_virtual(slot_token,&final_slot,&final_users,&session.recovery);
    (void)released; /* Keep the last initialization/failure stage after cleanup. */
    if(runtime_is_stopping())diagnostics_usb_stage(slot_token,"session closed by payload shutdown",0);
    usb_worker_mark_done(slot_token);
    return NULL;
}

typedef struct {
    vda_delete_context_t deletion;
    sc2_assignment_token_t assignment_token;
    int32_t virtual_handle;
} manager_start_context_t;

static int manager_create_virtual(uint32_t slot, int32_t *out_handle,
                                  int *out_bind_ok, void *opaque) {
    manager_start_context_t *context = (manager_start_context_t *)opaque;
    int bind_ok = 0;
    int32_t handle = create_vda_for_slot((int)slot, &bind_ok);
    context->virtual_handle = handle;
    *out_handle = handle;
    *out_bind_ok = bind_ok;
    if(handle==VDA_ASYNC_HANDLE){*out_handle=-1;return SLOT_LIFECYCLE_CREATE_PENDING;}
    return handle < 0 ? -1 : 0;
}

static int manager_start_usb_worker(slot_registry_token_t token,
                                    int32_t virtual_handle, int bind_ok,
                                    void *opaque) {
    manager_start_context_t *context = (manager_start_context_t *)opaque;
    usb_thread_arg_t *arg = malloc(sizeof(*arg));
    if (!arg) {
        gp_log("manager: malloc fail for slot[%u]\n", token.index);
        return -1;
    }
    arg->slot_token = token;
    arg->assignment_token = context->assignment_token;
    arg->bind_ok = bind_ok;

    if (token.index >= MAX_SLOTS || runtime_is_stopping()) {
        free(arg);
        return -1;
    }

    pthread_mutex_lock(&g_usb_workers_lock);
    usb_worker_record_t *record = &g_usb_workers[token.index];
    if (record->started) {
        if (!record->done) {
            pthread_mutex_unlock(&g_usb_workers_lock);
            gp_log("manager: prior USB worker still owns slot[%u]\n", token.index);
            free(arg);
            return -1;
        }
        pthread_t previous = record->thread;
        record->started = 0;
        pthread_mutex_unlock(&g_usb_workers_lock);
        int join_result = pthread_join(previous, NULL);
        if (join_result != 0) {
            gp_log("manager: completed USB worker join failed slot[%u] error=%d\n",
                   token.index, join_result);
            free(arg);
            return -1;
        }
        pthread_mutex_lock(&g_usb_workers_lock);
        record = &g_usb_workers[token.index];
    }
    if (runtime_is_stopping()) {
        pthread_mutex_unlock(&g_usb_workers_lock);
        free(arg);
        return -1;
    }
    record->token = token;
    record->started = 1;
    record->done = 0;
    int create_result = pthread_create(&record->thread, NULL, usb_hid_thread, arg);
    if (create_result != 0) {
        record->started = 0;
        record->done = 0;
        pthread_mutex_unlock(&g_usb_workers_lock);
        gp_log("manager: pthread_create fail slot[%u] error=%d\n",
               token.index, create_result);
        free(arg);
        return -1;
    }
    pthread_mutex_unlock(&g_usb_workers_lock);
    gp_log("manager: slot[%u] USB thread started handle=0x%x\n",
           token.index, (uint32_t)virtual_handle);
    connection_notice(1,"SteamController-PS5: USB reader ready — waiting for virtual DualSense/user selection");
    return 0;
}

static void observe_users(void) {
    int32_t users[4]={-1,-1,-1,-1},foreground=-1;
    int result=sceUserServiceGetLoginUserIdList(users);
    int fg_result=sceUserServiceGetForegroundUser(&foreground);
    struct timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now)!=0)return;
    user_session_observe(&g_users,result,users,fg_result,foreground,
        (uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u);
    user_session_snapshot_t snapshot;user_session_snapshot(&g_users,&snapshot);
    diagnostics_users(&snapshot);
}

/* Manager-only read-only system power observation; no wait/clear/write of flags. */
extern int sceKernelOpenEventFlag(intptr_t *,const char *);
extern int sceKernelPollEventFlag(intptr_t,uint64_t,unsigned,uint64_t *);
extern int sceKernelCloseEventFlag(intptr_t);
static intptr_t power_flag;
static int power_opened;
static void observe_power(void){
 uint64_t now=0,bits=0;if(monotonic_ms(&now)!=0)return;
 int result=0;
 if(!power_opened){result=sceKernelOpenEventFlag(&power_flag,"SceSystemStateMgrInfo");if(!result)power_opened=1;}
 if(power_opened)result=sceKernelPollEventFlag(power_flag,UINT64_MAX,2,&bits);
 if(result && power_opened){sceKernelCloseEventFlag(power_flag);power_opened=0;}
 pthread_mutex_lock(&g_vda_create_lock);
 int was=power_session_paused(&g_power);power_session_observe(&g_power,result,bits,now);
 pthread_mutex_unlock(&g_vda_create_lock);
 if(was!=power_session_paused(&g_power))gp_log("power: %s\n",was?"working; rediscovering owned Steam session":"rest requested; neutralizing and closing owned session");
}

/* ── Controller manager thread ────────────────────────────────────────── */
static void *controller_manager_thread(void *arg) {
    (void)arg;
    int scan = 0;
    gp_log("Manager thread started (MAX_SLOTS=%d)\n", MAX_SLOTS);

    while (!runtime_is_stopping()) {
        /* Do not clear the rest latch until every old USB owner joined. */
        if(power_session_paused(&g_power) && join_all_usb_workers()!=0){
            gp_log("power: worker join failed; retaining rest latch\n");runtime_sleep_ms(500);continue;
        }
        observe_power();
        pending_vda_poll(!power_session_paused(&g_power));
        observe_users();
        reap_finished_usb_workers();
        if (runtime_is_stopping()) break;
        if(power_session_paused(&g_power)){
            retry_releasing_slots();runtime_sleep_ms(500);continue;
        }
        static char devs[MAX_UGEN_DEVS][32];
        int n_devs = scan_ugen_devices(devs, MAX_UGEN_DEVS);
        retry_releasing_slots();

        for (int i = 0; i < n_devs; i++) {
            if (runtime_is_stopping()) break;
            const char *path = devs[i];

            /* Serialize assignment: if a controller is still awaiting the user's
             * button press to confirm its dialog, do not start another one. */
            if (sc2_assignment_owner() != 0) break;

            /* Identity is unique only for this live USB session. The registry
             * owns both duplicate detection and free-slot selection atomically. */
            uint32_t existing_slot;
            if (slot_registry_find_identity(&g_slots, path, &existing_slot) ==
                SLOT_REGISTRY_OK)
                continue;

            /* Try to identify controller */
            uint16_t vid=0, pid=0;
            if (!probe_one_path(path, &vid, &pid)) continue;

            slot_registry_token_t slot_token;
            int claim_result = slot_registry_claim(&g_slots, path, vid, pid,
                                                  &slot_token);
            if (claim_result != SLOT_REGISTRY_OK) {
                if (claim_result == SLOT_REGISTRY_FULL && (scan % 5) == 0)
                    gp_log("manager: all %d slots full\n", MAX_SLOTS);
                continue;
            }
            int slot = (int)slot_token.index;

            const char *name =
                (vid==VID_SWITCH && pid==PID_SWITCH) ? "Nintendo Switch Pro / 8BitDo" :
                (vid==VID_NATIVE && pid==PID_NATIVE) ? "8BitDo Native" :
                (vid==VID_XBOX   && pid==PID_XBOX)   ? "Xbox One S" :
                (vid==VID_STEAM  && pid==PID_STEAM_WIRED) ? "Steam Controller (2015)" :
                (vid==VID_STEAM  && pid==PID_SC2_PUCK)    ? "Steam Controller Puck" :
                (vid==VID_STEAM  && pid==PID_SC2_WIRED)   ? "Steam Controller (2026)" : "Unknown";

            gp_log("manager: %s at %s → slot[%d]\n", name, path, slot);
            int lazy = (vid==VID_STEAM && (pid==PID_SC2_PUCK || pid==PID_SC2_WIRED));
            if (!lazy) notify("Puckbridge: %s detected — assign user on screen", name);

            /* The assignment lease serializes the PS5 dialog. Slot ownership
             * remains generation-tagged even if that dialog times out. */
            sc2_assignment_token_t assignment_token = 0;
            if (!lazy) {
                assignment_token = sc2_assignment_claim(slot);
                if (assignment_token == 0) {
                    gp_log("manager: assignment lease unavailable for slot[%d]\n", slot);
                    slot_release(slot_token, "assignment lease unavailable");
                    continue;
                }
            }

            manager_start_context_t start_context = {
                { slot, "manager startup rollback" }, assignment_token, -1
            };
            slot_lifecycle_ops_t start_ops = {
                manager_create_virtual,
                manager_start_usb_worker,
                delete_vda_handle
            };
            int cleanup_result = SLOT_REGISTRY_OK;
            int start_result = slot_lifecycle_start(
                &g_slots, slot_token, !lazy, &start_ops, &start_context,
                &cleanup_result);
            if (start_result != SLOT_LIFECYCLE_OK) {
                if (assignment_token)
                    sc2_assignment_release(assignment_token);
                if (start_result == SLOT_LIFECYCLE_VDA_ATTACH_FAILED) {
                    gp_log("manager: slot[%d] VDA registration failed (handle=0x%x); not deleting an unowned/ambiguous handle\n",
                           slot, (uint32_t)start_context.virtual_handle);
                } else {
                    gp_log("manager: slot[%d] startup transaction failed (stage=%d, cleanup=%d)\n",
                           slot, start_result, cleanup_result);
                }
                if (cleanup_result != SLOT_REGISTRY_OK &&
                    cleanup_result != SLOT_REGISTRY_STALE)
                    gp_log("manager: slot[%d] startup cleanup deferred (registry result=%d)\n",
                           slot, cleanup_result);
            }
            /* One controller per scan pass — assignment gate blocks the rest
             * until the user confirms this one with a button press. */
            break;
        }

        /* Assignment timeout: if the user never presses a button, release the
         * gate after ~30s so the queue does not stall forever. */
        static int assign_wait = 0;
        static sc2_assignment_token_t assign_wait_token = 0;
        sc2_assignment_token_t current_assignment = sc2_assignment_owner();
        if (current_assignment != 0) {
            if (current_assignment != assign_wait_token) {
                assign_wait_token = current_assignment;
                assign_wait = 0;
            }
            if (++assign_wait > 15) {  /* 15 * 2s = 30s */
                int assign_slot = sc2_assignment_slot(current_assignment);
                if (sc2_assignment_release(current_assignment))
                    gp_log("manager: assignment timeout slot[%d] — releasing gate\n", assign_slot);
                assign_wait = 0;
                assign_wait_token = 0;
            }
        } else {
            assign_wait = 0;
            assign_wait_token = 0;
        }

        scan++;
        if ((scan % 5) == 0) {
            /* Log active slots every 10s */
            uint32_t active = slot_registry_count_claimed(&g_slots);
            if (active == 0 && (scan % 10) == 0)
                gp_log("manager: scan #%d — no controllers\n", scan);
        }
        runtime_sleep_ms(2000);
    }
    gp_log("manager: stopping scan; waiting for USB owners to clean up\n");
    if (join_all_usb_workers() != 0)
        gp_log("manager: one or more USB workers could not be joined\n");
    if(power_opened){sceKernelCloseEventFlag(power_flag);power_opened=0;}
    return NULL;
}

/* ── Credential elevation ─────────────────────────────────────────────── */
static int remove_pid_file_if_owned(void);

static credential_guard_result_t elevate_credentials(void) {
    static const uint8_t caps[CREDENTIAL_GUARD_CAPS_SIZE] = {
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
    };
    return credential_kernel_begin(
        getpid(), UINT64_C(0x3800000000010003), caps,
        &g_runtime_credentials);
}

static int restore_runtime_credentials(void) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        credential_guard_result_t result =
            credential_kernel_restore(&g_runtime_credentials);
        if (result == CREDENTIAL_GUARD_OK) return 0;
        gp_log("credential restore attempt %d failed: %s\n", attempt + 1,
               credential_guard_result_name(result));
        usleep(100000);
    }
    return -1;
}

static int fail_startup(const char *stage, const char *reason,
                        int result, int error) {
    startup_klog_error(stage, error);
    diagnostics_startup(reason,-1);
    gp_log("startup abort: stage=%s result=0x%08x errno=%d (%s): %s\n",
           stage, (unsigned)result, error,
           error ? strerror(error) : "no errno set", reason);
    if (restore_runtime_credentials() != 0)
        gp_log("startup abort: credentials remain elevated until process exit\n");
    if (remove_pid_file_if_owned() != 0)
        gp_log("startup abort: PID lock cleanup failed errno=%d\n", errno);
    slot_registry_destroy(&g_slots);
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fd >= 0) { close(g_log_fd); g_log_fd = -1; }
    pthread_mutex_unlock(&g_log_lock);
    return 1;
}

static int release_owned_slots(void) {
    for (int attempt = 0; attempt < 5; attempt++) {
        for (uint32_t i = 0; i < MAX_SLOTS; i++) {
            slot_registry_entry_t entry;
            if (slot_registry_snapshot_index(&g_slots, i, &entry) !=
                SLOT_REGISTRY_OK)
                continue;
            int result = slot_release(entry.token, "central runtime shutdown");
            if (result != SLOT_REGISTRY_OK && result != SLOT_REGISTRY_STALE)
                gp_log("shutdown: owned slot[%u] rollback retry %d returned %d\n",
                       i, attempt + 1, result);
        }
        if (slot_registry_count_claimed(&g_slots) == 0) return 0;
        usleep(250000);
    }
    return -1;
}

static int remove_pid_file_if_owned(void) {
    if (g_pid_lock_fd < 0) return 0;
    int fd = g_pid_lock_fd;
    g_pid_lock_fd = -1;
    return runtime_instance_release(PID_PATH, fd);
}

static int runtime_shutdown(void) {
    int safe_to_release = 1;
    int hook_rollback_pending = 0;
    if (g_runtime_shutdown_done) return 0;

    /* Close the only worker that can disconnect a physical DualSense before
     * the shared stop request. The module gate prevents new hand-off calls. */
    if (ds_handoff_stop() != 0) {
        gp_log("shutdown: DualSense hand-off worker join failed\n");
        safe_to_release = 0;
    }
    runtime_request_stop();

    /* Stop request producers and one-shot system workers before USB teardown. */
    if (webui_stop() != 0) {
        gp_log("shutdown: WebUI listener join failed\n");
        safe_to_release = 0;
    }
    if (bridge_probe_stop() != 0) {
        gp_log("shutdown: read-only bridge probe join failed\n");
        safe_to_release = 0;
    }

    /* The manager joins each reader only after its owner stopped USB transfers,
     * released haptics, closed endpoints and file descriptors, and neutralized
     * / deleted its registered virtual device. */
    if (g_manager_started) {
        int result = pthread_join(g_manager_tid, NULL);
        if (result == 0) g_manager_started = 0;
        else {
            gp_log("shutdown: manager join failed error=%d\n", result);
            safe_to_release = 0;
        }
    }
    if (!g_manager_started && join_all_usb_workers() != 0)
        safe_to_release = 0;

    /* Finish the one already-issued Add before final registry cleanup. There
     * is no second Add and no retry of an unknown device. All USB owners joined. */
    if(safe_to_release) {
        for(unsigned i=0;i<350;i++) {
            pending_vda_poll(0);
            pthread_mutex_lock(&g_vda_create_lock);int pending=g_pending_vda.active;
            pthread_mutex_unlock(&g_vda_create_lock);
            if(!pending)break;
            usleep(10000);
        }
        if(g_mbus_module) {dlclose(g_mbus_module);g_mbus_module=NULL;g_mbus_bind=NULL;g_mbus_loaded=0;}
    }

    /* Game hooks own remote import changes and must complete their rollback
     * before their status or shared state is allowed to go away. */
    int hooks_stop_result = game_hooks_stop();
    if (hooks_stop_result < 0) {
        gp_log("shutdown: game-hook worker join / rollback failed\n");
        safe_to_release = 0;
    } else if (hooks_stop_result == GAME_HOOKS_STOP_ROLLBACK_PENDING) {
        hook_rollback_pending = 1;
        gp_log("shutdown: hook worker joined after bounded rollback; target gateway remains mapped for lease fallback until game exit or later cleanup\n");
    }
    sc2_feed_stop();
    if (sc2_select_stop() != 0) {
        gp_log("shutdown: profile watcher join failed\n");
        safe_to_release = 0;
    }
    if (g_klog_started) {
        atomic_store(&g_klog_stop, 1);
        int result = pthread_join(g_klog_tid, NULL);
        if (result == 0) g_klog_started = 0;
        else {
            gp_log("shutdown: klog capture join failed error=%d\n", result);
            safe_to_release = 0;
        }
    }

    if (!safe_to_release) {
        gp_log("shutdown: retaining shared state and registry until all owners join\n");
        return -1;
    }
    if (release_owned_slots() != 0) {
        gp_log("shutdown: virtual-device rollback still pending; registry retained\n");
        return -1;
    }

    int credentials_restored = restore_runtime_credentials() == 0;
    if (!credentials_restored)
        gp_log("shutdown: credentials could not be restored; process exit is the final rollback boundary\n");

    slot_registry_destroy(&g_slots);
    if (remove_pid_file_if_owned() != 0)
        gp_log("shutdown: PID lock cleanup failed errno=%d\n", errno);
    gp_log("shutdown: all owned devices removed and workers joined\n");
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fd >= 0) { close(g_log_fd); g_log_fd = -1; }
    pthread_mutex_unlock(&g_log_lock);
    g_runtime_shutdown_done = 1;
    return credentials_restored && !hook_rollback_pending ? 0 : -2;
}

/* ── main ─────────────────────────────────────────────────────────────── */
int main(void) {
    int32_t userId=-1, fgUser=-1; int ret;
    int startup_result = 0;
    struct sigaction stop_action;

    runtime_control_reset();
    storage_status_t startup_storage;
    if (runtime_workdir_prepare(LOG_DIR, &startup_storage) != 0) {
        startup_klog_storage("workdir", &startup_storage);
        return 1;
    }
    memset(&stop_action, 0, sizeof(stop_action));
    stop_action.sa_handler = signal_stop_handler;
    sigemptyset(&stop_action.sa_mask);

    errno = 0;
    int registry_result = slot_registry_init(&g_slots);
    int registry_error = errno;
    if (registry_result != SLOT_REGISTRY_OK) {
        startup_klog_error("slot-registry/init", registry_error);
        gp_log("startup stage=slot-registry/init failed result=%d errno=%d (%s)\n",
               registry_result, registry_error,
               registry_error ? strerror(registry_error) : "no errno set");
        return 1;
    }
    if (sigaction(SIGTERM, &stop_action, NULL) != 0 ||
        sigaction(SIGINT, &stop_action, NULL) != 0) {
        int error = errno;
        startup_klog_error("signal-handlers", error);
        slot_registry_destroy(&g_slots);
        return 1;
    }
    if (runtime_instance_acquire_report(PID_PATH, &g_pid_lock_fd,
                                        &startup_storage) != 0) {
        startup_klog_storage("pid-lock", &startup_storage);
        slot_registry_destroy(&g_slots);
        return 1;
    }
    /* Rotate only after this process owns the instance lock, so a duplicate
     * launch cannot destroy the live instance's diagnostics. */
    ghostpad_status_log_reset();
    if (g_log_fd < 0) {
        startup_klog_storage("logging", &g_log_open_status);
        gp_log("file logging unavailable stage=%s errno=%d (%s); continuing with kernel and memory diagnostics\n",
               storage_stage_name(g_log_open_status.stage),
               g_log_open_status.error,
               g_log_open_status.error ? strerror(g_log_open_status.error)
                                       : "no errno set");
    } else {
        gp_log("startup stage=pid-lock acquired; file logging ready\n");
    }
    gp_log("SteamController-PS5 %s starting — one active Steam session\n",STEAMCONTROLLER_VERSION);
    ret = notify("SteamController-PS5: starting — connect Steam Controller by USB-C or Valve Puck");
    if (ret != 0) {
        gp_log("startup stage=notification failed result=0x%08x\n", (unsigned)ret);
    } else {
        gp_log("startup stage=notification accepted\n");
    }

    load_runtime_policy(&g_runtime_policy);
    bridge_probe_set_policy(g_runtime_policy.enable_bridge_probe);
    diagnostics_runtime("initializing services",0,kernel_get_fw_version(),&g_runtime_policy);
    diagnostics_webui(0);

    errno = 0;
    ret=sceUserServiceInitialize(NULL);
    int user_service_error = errno;
    if (ret != 0) {
        startup_klog_error("user-service/initialize", user_service_error);
        gp_log("startup stage=user-service/initialize failed result=0x%08x errno=%d (%s); continuing user discovery\n",
               (unsigned)ret, user_service_error,
               user_service_error ? strerror(user_service_error) : "no errno set");
    } else {
        gp_log("startup stage=user-service/initialize accepted\n");
    }
    int initial_result=sceUserServiceGetInitialUser(&userId);
    int foreground_result=sceUserServiceGetForegroundUser(&fgUser);
    int32_t logged_users[4]={-1,-1,-1,-1};
    int list_result=sceUserServiceGetLoginUserIdList(logged_users);
    struct timespec startup_now;
    if(clock_gettime(CLOCK_MONOTONIC,&startup_now)==0)
        user_session_observe(&g_users,list_result,logged_users,foreground_result,fgUser,
            (uint64_t)startup_now.tv_sec*1000u+(uint64_t)startup_now.tv_nsec/1000000u);
    g_inject_uid=-1;
    if(list_result==0)for(int i=0;i<4;i++) {
        if(foreground_result==0 && fgUser>0 && logged_users[i]==fgUser)g_inject_uid=fgUser;
    }
    if(g_inject_uid<0 && initial_result==0 && list_result==0)
        for(int i=0;i<4;i++)if(userId>0 && logged_users[i]==userId)g_inject_uid=userId;
    gp_log("UserService initial/foreground/list results=%d/%d/%d; no automatic virtual-user binding\n",
        initial_result,foreground_result,list_result);

    errno = 0;
    credential_guard_result_t credential_result = elevate_credentials();
    int credential_error = errno;
    if (credential_result != CREDENTIAL_GUARD_OK)
        return fail_startup("credentials/elevate",
                            credential_guard_result_name(credential_result),
                            credential_result, credential_error);

    errno = 0;
    ret=scePadInit();
    int pad_init_error = errno;
    gp_log("startup stage=pad/init result=0x%08x errno=%d (%s)\n",
           (unsigned)ret, pad_init_error,
           pad_init_error ? strerror(pad_init_error) : "no errno set");
    if (ret != 0)
        return fail_startup("pad/init", "scePadInit failed", ret,
                            pad_init_error);
    errno = 0;
    ret=scePadSetProcessPrivilege(1);
    int pad_privilege_error = errno;
    gp_log("startup stage=pad/set-process-privilege result=0x%08x errno=%d (%s)\n",
           (unsigned)ret, pad_privilege_error,
           pad_privilege_error ? strerror(pad_privilege_error) : "no errno set");
    if (ret != 0)
        return fail_startup("pad/set-process-privilege",
                            "scePadSetProcessPrivilege(1) failed", ret,
                            pad_privilege_error);

    /* The optional hand-off observer is separate from the bounded, dedicated
     * pending-registration reader. Passive hand-off observation
     * is unnecessary when that optional feature is disabled. */
    if (g_runtime_policy.enable_ds_handoff) {
        if (pthread_create(&g_klog_tid, NULL, klog_capture_thread, NULL)==0) {
            g_klog_started = 1;
            gp_log("optional hand-off observer started\n");
        } else {
            gp_log("optional hand-off observer unavailable\n");
        }
    }

    /* Remap portal + per-game profile switching */
    sc2_notify_fn = notify_str;
    if (!g_signal_stop && !runtime_is_stopping()) sc2_select_start();
    /* Raw feed for Playden titles (docs/RAW_FEED.md). Optional: the pad path works without it. */
    if (!g_signal_stop && !runtime_is_stopping()) (void)sc2_feed_start(feed_running_title);
    if (g_runtime_policy.enable_bridge_probe && g_inject_uid>0 &&
        !g_signal_stop && !runtime_is_stopping())
        bridge_probe_start(g_inject_uid);
    if (g_runtime_policy.enable_game_hooks &&
        !g_signal_stop && !runtime_is_stopping())
        game_hooks_start();
    if (g_runtime_policy.enable_ds_handoff &&
        !g_signal_stop && !runtime_is_stopping())
        ds_handoff_start();
    if (g_runtime_policy.enable_webui &&
        !g_signal_stop && !runtime_is_stopping()) {
        gp_log("startup stage=webui starting\n");
        errno = 0;
        ret = webui_start(notify_str);
        int webui_error = errno;
        if (ret != 0) {
            int reported_error = webui_error ? webui_error : EIO;
            startup_klog_error("webui/start", reported_error);
            gp_log("startup stage=webui/start failed result=%d errno=%d (%s); controller startup continues\n",
                   ret, reported_error, strerror(reported_error));
        } else {
            gp_log("startup stage=webui ready\n");
        }
    }
    gp_log("safe mode defaults: game-memory probe/hooks and DualSense hand-off require explicit runtime-policy opt-in; WebUI is loopback-only without a code; USB accepts only Steam Controller 2026 identities\n");
    if (!g_runtime_policy.enable_game_hooks)
        gp_log("in-game vibration/trigger feedback unavailable: ENABLE_GAME_HOOKS=0; manual WebUI haptics still work\n");

    /* Start controller manager — handles all detection, VDA creation, USB threads */
    if (!g_signal_stop && !runtime_is_stopping()) {
        gp_log("startup stage=controller-manager starting\n");
        int manager_result = pthread_create(&g_manager_tid, NULL,
                                            controller_manager_thread, NULL);
        if (manager_result == 0) {
            g_manager_started = 1;
            gp_log("startup stage=controller-manager ready\n");
        } else {
            gp_log("startup stage=controller-manager failed error=%d (%s); no USB controllers will be managed\n",
                   manager_result, strerror(manager_result));
            startup_result = 1;
        }
    }

    diagnostics_startup(g_manager_started?"running; waiting for Steam Controller":"USB manager startup failed",startup_result);
    /* Keep-alive until SIGINT/SIGTERM; handlers only set this signal-safe flag. */
    uint32_t tick = 0;
    while (g_manager_started && !g_signal_stop && !runtime_is_stopping()) {
        usleep(1000000);
        if (g_signal_stop || runtime_is_stopping()) break;
        tick++;
        if (tick % 10 == 0) {
            uint32_t active = slot_registry_count_claimed(&g_slots);
            gp_log("alive tick=%u active_slots=%u\n", tick, active);
        }
    }
    diagnostics_startup("stopping",0);
    /* Owners that cannot join must not keep credentials elevated or the PID
     * lock behind forever. Retry for a bounded window, then restore the two
     * process-wide rollback boundaries and exit with failure; the OS reclaims
     * any remaining threads and mappings. */
    enum { SHUTDOWN_RETRY_LIMIT = 30 };
    int shutdown_result = runtime_shutdown();
    for (int attempt = 0; shutdown_result == -1 && attempt < SHUTDOWN_RETRY_LIMIT; ++attempt) {
        gp_log("shutdown: waiting before retrying owner cleanup (attempt %d/%d)\n",
               attempt + 1, SHUTDOWN_RETRY_LIMIT);
        sleep(1);
        shutdown_result = runtime_shutdown();
    }
    if (shutdown_result == -1) {
        gp_log("shutdown: cleanup did not converge; forcing credential restore and PID release\n");
        if (restore_runtime_credentials() != 0)
            gp_log("shutdown: forced credential restore failed\n");
        if (remove_pid_file_if_owned() != 0)
            gp_log("shutdown: forced PID lock cleanup failed errno=%d\n", errno);
        startup_result = 1;
    } else if (shutdown_result == -2) startup_result = 1;
    return startup_result;
}
