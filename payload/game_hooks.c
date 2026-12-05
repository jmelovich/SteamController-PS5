#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

/* game_hooks.c — installs the in-game hooks when a game runs and feeds them.
 * Settings persist in /data/ghostpad/settings.ini. */
#include "private_file.h"
#include "game_hooks.h"
#include "bridge/wireless_ds4.h"
#include "sc2_profile.h"
#include "sc2_haptics.h"
#include "sc2_status.h"
#include "sc2_gyro.h"
#include "sc2_trigfx.h"
#include "runtime_control.h"
#include "game_hook_safety.h"
#include "runtime_policy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#ifdef GAME_HOOKS_TEST
#include <stdatomic.h>
static atomic_int g_test_stop;
#endif

void ghostpad_status_log(const char *fmt, ...);
#define LOG(...) ghostpad_status_log("[GC] " __VA_ARGS__)
#ifndef GAME_HOOKS_SETTINGS_PATH
#define GAME_HOOKS_SETTINGS_PATH "/data/ghostpad/settings.ini"
#endif

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_settings_io_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_toggle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_hooks_thread;
static int g_hooks_thread_started;
/* Set by game_hooks_stop so a runtime toggle can join the worker without
 * setting the process-wide stop request used at shutdown. */
static int g_stop_requested;
/* Written by the worker and observed only after pthread_join synchronizes. */
static int g_shutdown_rollback_pending;
typedef struct {
    int input_on, vibe_on, mode, audio_on;
} GameHookSettings;
static GameHookSettings g_settings = { 0, 0, 2, 1 }; /* hooks are opt-in; mode: both, last used, SC2 only */
static int g_owner = 0;
static ScePadData g_pad; static int g_pad_conn = 0; static uint32_t g_pad_seq = 0;
static int g_active = 0;
static struct {
    char title[SC2_ID_MAX + 1];
    int  state;              /* 0 off, 1 waiting, 2 hooked, 3 failed */
    char why[96];
    pid_t pid; intptr_t args;
    PbStatus st;
} g;

static void hook_sleep_us(long microseconds) {
    struct timespec remaining = {microseconds / 1000000, (microseconds % 1000000) * 1000};
    while (nanosleep(&remaining, &remaining) != 0 && errno == EINTR) {}
}

static int64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static GameHookSettings settings_snapshot(void) {
    GameHookSettings settings;
    pthread_mutex_lock(&g_lock);
    settings = g_settings;
    pthread_mutex_unlock(&g_lock);
    return settings;
}

static void active_set(int active) {
    pthread_mutex_lock(&g_lock);
    g_active = active ? 1 : 0;
    pthread_mutex_unlock(&g_lock);
}

static int parse_settings_integer(const char *text, long *value) {
    char *end;
    long parsed;
    if (!text || !value) return 0;
    errno = 0;
    parsed = strtol(text, &end, 10);
    if (end == text || errno == ERANGE) return 0;
    while (*end == ' ' || *end == '\t') end++;
    if (*end == '\r') end++;
    if (*end == '\n') end++;
    if (*end != '\0') return 0;
    *value = parsed;
    return 1;
}

static void load_settings(void) {
    FILE *f = private_text_read(GAME_HOOKS_SETTINGS_PATH); if (!f) return;
    GameHookSettings settings = { 0, 0, 2, 1 };
    char l[128];
    long value;
    while (fgets(l, sizeof(l), f)) {
        if (!strncmp(l, "GAME_INPUT=", 11) &&
            parse_settings_integer(l + 11, &value) && (value == 0 || value == 1))
            settings.input_on = (int)value;
        if (!strncmp(l, "GAME_VIBRATION=", 15) &&
            parse_settings_integer(l + 15, &value) && (value == 0 || value == 1))
            settings.vibe_on = (int)value;
        if (!strncmp(l, "GAME_AUDIO_HAPTICS=", 19) &&
            parse_settings_integer(l + 19, &value) && (value == 0 || value == 1))
            settings.audio_on = (int)value;
        if (!strncmp(l, "GAME_PRIORITY=", 14) &&
            parse_settings_integer(l + 14, &value))
            settings.mode = value >= 0 && value <= 2 ? (int)value : 1;
    }
    fclose(f);
    pthread_mutex_lock(&g_lock);
    g_settings = settings;
    pthread_mutex_unlock(&g_lock);
}

static void set_state(int st, const char *why) {
    pthread_mutex_lock(&g_lock);
    g.state = st; snprintf(g.why, sizeof(g.why), "%s", why ? why : "");
    pthread_mutex_unlock(&g_lock);
}

void game_hooks_feed(const ScePadData *pad, int connected) {
    pthread_mutex_lock(&g_lock);
    if (pad) g_pad = *pad;
    g_pad_conn = connected;
    g_pad_seq++;
    pthread_mutex_unlock(&g_lock);
}

int game_hooks_input_active(void) {
    pthread_mutex_lock(&g_lock);
    int active = g_active;
    pthread_mutex_unlock(&g_lock);
    return active;
}

static int sc2_in_use(const ScePadData *p) {
    if (p->buttons) return 1;
    int v[4] = { p->leftStick.x, p->leftStick.y, p->rightStick.x, p->rightStick.y };
    for (int i = 0; i < 4; i++) if (v[i] < 128 - 40 || v[i] > 128 + 40) return 1;
    return p->analogButtons.l2 > 40 || p->analogButtons.r2 > 40 || p->touchData.fingers;
}

static void to_frame(const ScePadData *p, PbPublishFrame *f) {
    memset(f, 0, sizeof(*f));
    f->buttons = p->buttons;
    f->lx = p->leftStick.x;  f->ly = p->leftStick.y;
    f->rx = p->rightStick.x; f->ry = p->rightStick.y;
    f->l2 = p->analogButtons.l2; f->r2 = p->analogButtons.r2;
    f->move_l = (abs((int)f->lx - 128) > 12 || abs((int)f->ly - 128) > 12);
    f->move_r = (abs((int)f->rx - 128) > 12 || abs((int)f->ry - 128) > 12) || sc2_gyro_is_moving();
    f->fingers = p->touchData.fingers;
    for (int i = 0; i < 2 && i < f->fingers; i++) {
        f->tx[i] = p->touchData.touch[i].x; f->ty[i] = p->touchData.touch[i].y; f->tid[i] = p->touchData.touch[i].finger;
    }
}

static int unhook(const char *why) {
    if (g.state == 2 && g.pid > 0) {
        if (kill(g.pid, 0) != 0) {
            if (errno != ESRCH) {
                LOG("game hooks: cannot verify process %d (%s, errno=%d)\n",
                    g.pid, why, errno);
                active_set(0);
                return -1;
            }
        } else {
            int r = pb_hooks_remove(g.pid, g.args);
            LOG("game hooks: removal from %s returned %d (%s)\n",
                g.title, r, why);
            if (r != 0 && r != PB_HOOKS_REMOVE_CONFLICT) {
                active_set(0);
                return -1;
            }
            if (r == PB_HOOKS_REMOVE_CONFLICT)
                LOG("game hooks: left a later owner’s import slot unchanged\n");
        }
    }
    active_set(0);
    g.pid = -1; g.args = 0;
    return 0;
}

static void *hooks_thread(void *arg) {
    (void)arg;
    char cur[SC2_ID_MAX + 1] = "";
    int64_t title_since = 0, next_try = 0, next_stat = 0;
    int tries = 0, rumbling = 0;
    uint32_t last_vseq = 0, last_pad_seq = 0, last_native_act = 0, last_aseq = 0, last_tseq = 0;
    int64_t last_hap_ms = 0;
    int last_in = -1, last_vib = -1, rollback_pending = 0;

    for (;;) {
        if (runtime_is_stopping() ||
            __atomic_load_n(&g_stop_requested, __ATOMIC_ACQUIRE)) break;
#ifdef GAME_HOOKS_TEST
        if (atomic_load_explicit(&g_test_stop, memory_order_relaxed)) break;
#endif
        char t[SC2_ID_MAX + 1], a[SC2_ID_MAX + 1], o[SC2_ID_MAX + 1];
        sc2_select_status(t, a, o);
        int64_t now = now_ms();
        GameHookSettings settings = settings_snapshot();
        int want_in = settings.input_on, want_vib = settings.vibe_on;

        if (strcmp(t, cur) || want_in != last_in || want_vib != last_vib) {   /* game or settings changed */
            if (rumbling) { sc2_haptic_rumble_set(0, 0); rumbling = 0; }
            if (g.state == 2 && unhook(!strcmp(t, cur) ? "settings changed" : "game changed") != 0)
                rollback_pending = 1;
            else { active_set(0); g.pid = -1; g.args = 0; }
            snprintf(cur, sizeof(cur), "%s", t);
            last_in = want_in; last_vib = want_vib;
            title_since = strcmp(t, g.title) ? now : title_since;
            tries = 0; next_try = 0; last_vseq = 0; last_tseq = 0;
            sc2_trigfx_clear(); sc2_trigfx_enable(0);
            pthread_mutex_lock(&g_lock);
            snprintf(g.title, sizeof(g.title), "%s", t);
            memset(&g.st, 0, sizeof(g.st));
            pthread_mutex_unlock(&g_lock);
            if (rollback_pending)
                set_state(2, "hook removal pending; retaining target ownership");
            else
                set_state(0, "");
        }

        if (rollback_pending) {
            if (unhook("retrying incomplete rollback") != 0) {
                set_state(2, "hook removal pending; retrying safely");
                hook_sleep_us(100000);
                continue;
            }
            rollback_pending = 0;
            set_state(0, "");
        }

        /* Playden's Wine titles read the controller through the raw feed (sc2_feed.h); a hook in Wine's process
         * would merge a second copy of the input. */
        int playden_title = !strncmp(cur, "FAKE78", 6);
        if ((!want_in && !want_vib) || !cur[0] || playden_title) {
            if (g.state != 0) set_state(0, !cur[0] ? "no game running" : playden_title ? "Playden title: raw feed" : "off");
            hook_sleep_us(250000); continue;
        }

        if (g.state != 2) {
            if (g.state == 3 && tries >= 12) { hook_sleep_us(250000); continue; }
            if (tries >= 40) { set_state(3, "gave up: game never finished loading its pad library"); tries = 12; continue; }
            if (now - title_since < 1500 || now < next_try) {
                if (g.state != 1) set_state(1, "waiting for the game to finish loading");
                hook_sleep_us(100000); continue;
            }
            pid_t pid; intptr_t args; char why[96];
            int r = pb_hooks_install(want_in, want_vib, settings.audio_on, &pid, &args, why, sizeof(why));
            tries++;
            LOG("game hooks: install on %s (input=%d vibration=%d) → %d (%s)\n", cur, want_in, want_vib, r, why);
            if (r == 1 || r == PB_HOOKS_INSTALL_PENDING) {
                pthread_mutex_lock(&g_lock);
                g.pid = pid; g.args = args; g.state = 2;
                snprintf(g.why, sizeof(g.why), "%s", why);
                pthread_mutex_unlock(&g_lock);
                active_set(r == 1 && want_in);
                if (r == PB_HOOKS_INSTALL_PENDING) { rollback_pending = 1; continue; }
            } else {
                set_state(r == -4 ? 1 : 3, why);
                next_try = now + (r == -4 ? 1000 : 5000);
            }
            continue;
        }

        if (kill(g.pid, 0) != 0) {                  /* game process gone */
            if (errno != ESRCH) { hook_sleep_us(100000); continue; }
            if (rumbling) { sc2_haptic_rumble_set(0, 0); rumbling = 0; }
            active_set(0); g.pid = -1; g.args = 0; title_since = now; tries = 0;
            last_tseq = 0; sc2_trigfx_clear(); sc2_trigfx_enable(0);
            set_state(1, "game restarted, hooking again");
            continue;
        }

        PbStatus st; int have_st = pb_hooks_read(g.pid, g.args, &st) == 0;

        ScePadData p; int conn; uint32_t seq;
        pthread_mutex_lock(&g_lock); p = g_pad; conn = g_pad_conn; seq = g_pad_seq; pthread_mutex_unlock(&g_lock);

        /* Which controller is active right now.
         *   input merge off (Option A, the usual path): the Steam Controller is
         *     the active pad whenever it is connected; when it sleeps/turns off
         *     its virtual pad is removed and the DualSense is player 1.
         *   input merge on: fall back to the last-used owner logic. */
        pthread_mutex_lock(&g_lock);
        int prev_owner = g_owner;
        pthread_mutex_unlock(&g_lock);
        int owner = prev_owner;
        if (!want_in) {
            owner = conn ? 1 : 0;
        } else if (settings.mode == 2) owner = 1;
        else if (settings.mode == 0) owner = 0;
        else {
            if (conn && sc2_in_use(&p)) owner = 1;
            else if (have_st && st.native_act != last_native_act) owner = 0;
            if (!conn) owner = 0;
        }
        pthread_mutex_lock(&g_lock);
        g_owner = owner;
        pthread_mutex_unlock(&g_lock);
        if (have_st) last_native_act = st.native_act;
        int sc2_active = conn && (want_in ? (owner == 1) : 1);

        /* Silence the DualSense's haptics/speaker only while the Steam
         * Controller is the active pad. Written every loop (even with input
         * merge off), so it is authoritative on its own. */
        pb_hooks_set_silence(g.pid, g.args, (settings.audio_on && sc2_active) ? 1 : 0);

        if (owner != prev_owner) {
            LOG("game hooks: %s now controls the player\n", owner ? "Steam Controller" : "DualSense");
            if (!sc2_active && rumbling) { sc2_haptic_rumble_set(0, 0); rumbling = 0; }
        }

        /* input merge path (only when enabled): publish the SC2 frame */
        if (want_in && (seq != last_pad_seq || owner != prev_owner || now >= next_stat)) {
            last_pad_seq = seq;
            PbPublishFrame f; to_frame(&p, &f);
            pb_hooks_publish(g.pid, g.args, &f, conn, settings.mode, owner, settings.audio_on);
        }

        /* audio haptics (PS5 games): actuator levels → Steam Controller rumble,
         * only while the Steam Controller is the active pad */
        if (have_st && settings.audio_on && sc2_active && st.aseq != last_aseq) {
            last_aseq = st.aseq; last_hap_ms = now;
            if (sc2_status_haptics_available()) {
                uint32_t l = st.hap_l * 3u, r = st.hap_r * 3u;   /* voice-coil levels are small */
                if (l > 255) l = 255; if (r > 255) r = 255;
                sc2_haptic_rumble_set((uint16_t)(l << 8), (uint16_t)(r << 8));
                rumbling = (l || r);
            }
        } else if (rumbling && last_hap_ms && (!sc2_active || (settings.audio_on && now - last_hap_ms > 120))) {
            sc2_haptic_rumble_set(0, 0); rumbling = 0; last_hap_ms = 0;
        }

        /* adaptive trigger effects: kept per trigger, felt while the Steam
         * Controller is the active pad */
        sc2_trigfx_enable(want_vib && sc2_active);
        if (have_st && st.tseq != last_tseq) {
            if (!last_tseq) LOG("game hooks: first trigger effect from %s\n", cur);
            last_tseq = st.tseq;
            sc2_trigfx_set(0, st.tcmd[0]);
            sc2_trigfx_set(1, st.tcmd[1]);
        }

        /* classic vibration (PS4 games): forward to SC2 while it is the active pad */
        if (have_st) {
            if (want_vib && sc2_active && st.vseq != last_vseq) {
                if (!last_vseq) LOG("game hooks: first vibration from %s (handle 0x%08x)\n", cur, (uint32_t)st.vhandle);
                last_vseq = st.vseq;
                if (sc2_status_haptics_available()) {
                    sc2_haptic_rumble_set((uint16_t)(st.vlarge << 8), (uint16_t)(st.vsmall << 8));
                    rumbling = st.vlarge || st.vsmall;
                }
            }
            pthread_mutex_lock(&g_lock); g.st = st; pthread_mutex_unlock(&g_lock);
        }
        if (now >= next_stat) next_stat = now + 500;
        hook_sleep_us(8000);
    }
    if (rumbling) sc2_haptic_rumble_set(0, 0);
    sc2_trigfx_clear();
    sc2_trigfx_enable(0);
    g_shutdown_rollback_pending = 0;
    if (g.state == 2 && g.pid > 0) {
        PbPublishFrame neutral;
        memset(&neutral, 0, sizeof(neutral));
        neutral.lx = neutral.ly = neutral.rx = neutral.ry = 128;
        int publish_result = pb_hooks_publish(g.pid, g.args, &neutral,
                                               0, 2, 0, 0);
        int silence_result = pb_hooks_set_silence(g.pid, g.args, 0);
        if (publish_result != 0 || silence_result != 0)
            LOG("game hooks: shutdown neutralization incomplete (input=%d audio=%d); target leases remain authoritative\n",
                publish_result, silence_result);
    }
    unsigned failed_attempts = 0;
    while (unhook("runtime shutdown") != 0) {
        failed_attempts++;
        g_shutdown_rollback_pending = 1;
        if (!game_hook_shutdown_retry(failed_attempts)) break;
        hook_sleep_us(100000);
    }
    active_set(0);
    if (g_shutdown_rollback_pending) {
        set_state(2, "rollback incomplete; target gateway retained for lease fallback");
        LOG("game hooks: rollback still pending after %u attempts; leaving target-resident gateway mapped for input/audio lease fallback\n",
            failed_attempts);
    } else {
        set_state(0, "stopped");
    }
    return NULL;
}

void game_hooks_start(void) {
    if (__atomic_load_n(&g_hooks_thread_started, __ATOMIC_ACQUIRE) || g_shutdown_rollback_pending) {
        LOG("game hooks: restart refused while worker or rollback ownership is retained\n");
        return;
    }
#ifdef GAME_HOOKS_TEST
    atomic_store_explicit(&g_test_stop, 0, memory_order_relaxed);
#endif
    __atomic_store_n(&g_stop_requested, 0, __ATOMIC_RELEASE);
    load_settings();
    g.pid = -1;
    g_shutdown_rollback_pending = 0;
    int r = pthread_create(&g_hooks_thread, NULL, hooks_thread, NULL);
    if (r == 0) {
        __atomic_store_n(&g_hooks_thread_started, 1, __ATOMIC_RELEASE);
    }
    else LOG("game hooks: worker thread failed (%d)\n", r);
}

int game_hooks_stop(void) {
    __atomic_store_n(&g_stop_requested, 1, __ATOMIC_RELEASE);
#ifdef GAME_HOOKS_TEST
    atomic_store_explicit(&g_test_stop, 1, memory_order_relaxed);
#endif
    if (!__atomic_load_n(&g_hooks_thread_started, __ATOMIC_ACQUIRE))
        return g_shutdown_rollback_pending ?
            GAME_HOOKS_STOP_ROLLBACK_PENDING : GAME_HOOKS_STOP_OK;
    int result = pthread_join(g_hooks_thread, NULL);
    if (result != 0) return -1;
    __atomic_store_n(&g_hooks_thread_started, 0, __ATOMIC_RELEASE);
    return g_shutdown_rollback_pending ?
        GAME_HOOKS_STOP_ROLLBACK_PENDING : GAME_HOOKS_STOP_OK;
}

#ifdef GAME_HOOKS_TEST
void game_hooks_test_stop(void) {
    (void)game_hooks_stop();
}
#endif

int game_hooks_configure(int input_on, int vibe_on, int mode, int audio_on) {
    pthread_mutex_lock(&g_settings_io_lock);
    GameHookSettings candidate = settings_snapshot();
    if (input_on >= 0) candidate.input_on = input_on ? 1 : 0;
    if (vibe_on >= 0) candidate.vibe_on = vibe_on ? 1 : 0;
    if (mode >= 0 && mode <= 2) candidate.mode = mode;
    if (audio_on >= 0) candidate.audio_on = audio_on ? 1 : 0;
    char text[128];
    int n = snprintf(text, sizeof(text),
        "GAME_INPUT=%d\nGAME_VIBRATION=%d\nGAME_PRIORITY=%d\nGAME_AUDIO_HAPTICS=%d\n",
        candidate.input_on, candidate.vibe_on, candidate.mode, candidate.audio_on);
    int result = n > 0 && (size_t)n < sizeof(text) ?
        private_text_replace(GAME_HOOKS_SETTINGS_PATH, text, (size_t)n) : -1;
    if (!result) {
        pthread_mutex_lock(&g_lock);
        g_settings = candidate;
        pthread_mutex_unlock(&g_lock);
    }
    pthread_mutex_unlock(&g_settings_io_lock);
    if (result) LOG("game hooks: settings persistence failed; previous settings retained\n");
    return result;
}
int game_hooks_set_audio(int on) { return game_hooks_configure(-1, -1, -1, on); }
int game_hooks_set(int input_on, int vibe_on, int mode) {
    return game_hooks_configure(input_on, vibe_on, mode, -1);
}

/* Persist the complete policy so the toggle also survives a payload restart.
 * The file remains the single source of truth read by main at startup. */
static int persist_hooks_policy(const runtime_policy_t *policy) {
    char text[256];
    int length = runtime_policy_serialize(policy, text, sizeof(text));
    if (length <= 0) return -1;
    return private_text_replace(RUNTIME_POLICY_PATH, text, (size_t)length);
}

int game_hooks_set_runtime_enabled(int enable, char *message, size_t capacity) {
    if (!message || !capacity) return -1;
    message[0] = 0;
    pthread_mutex_lock(&g_toggle_lock);
    runtime_policy_t policy;
    int loaded = runtime_policy_load_file(RUNTIME_POLICY_PATH, &policy);
    if (loaded < 0) {
        if (!enable) {
            (void)game_hooks_stop();
            snprintf(message, capacity,
                     "Game hooks stopped for this run, but the runtime policy is invalid and was not changed");
            pthread_mutex_unlock(&g_toggle_lock);
            return -1;
        }
        snprintf(message, capacity,
                 "Runtime policy is invalid or inaccessible; refusing to enable game hooks");
        pthread_mutex_unlock(&g_toggle_lock);
        return -1;
    }
    if (enable) {
        if (runtime_is_stopping()) {
            snprintf(message, capacity, "Payload is stopping; game hooks were not enabled");
            pthread_mutex_unlock(&g_toggle_lock);
            return -1;
        }
        if (policy.enable_direct_hid) {
            snprintf(message, capacity,
                     "Disable ENABLE_DIRECT_HID before enabling game hooks");
            pthread_mutex_unlock(&g_toggle_lock);
            return -1;
        }
        if (game_hooks_worker_active()) {
            snprintf(message, capacity, "Game hooks are already enabled");
            pthread_mutex_unlock(&g_toggle_lock);
            return 0;
        }
        policy.enable_game_hooks = 1;
        if (persist_hooks_policy(&policy) != 0) {
            snprintf(message, capacity, "Could not persist the runtime policy; game hooks were not enabled");
            pthread_mutex_unlock(&g_toggle_lock);
            return -1;
        }
        game_hooks_start();
        if (!game_hooks_worker_active()) {
            policy.enable_game_hooks = 0;
            (void)persist_hooks_policy(&policy);
            snprintf(message, capacity,
                     "Game-hook worker could not start; policy reverted. Restart the payload and retry");
            pthread_mutex_unlock(&g_toggle_lock);
            return -1;
        }
        snprintf(message, capacity,
                 "Game hooks enabled (experimental). Start or restart the game; it attaches a few seconds after launch");
        pthread_mutex_unlock(&g_toggle_lock);
        return 0;
    }
    policy.enable_game_hooks = 0;
    (void)persist_hooks_policy(&policy);
    int stopped = game_hooks_stop();
    if (stopped < 0) {
        snprintf(message, capacity,
                 "Game hooks disabled in the policy, but the worker could not be joined; restart the payload");
        pthread_mutex_unlock(&g_toggle_lock);
        return -1;
    }
    if (stopped == GAME_HOOKS_STOP_ROLLBACK_PENDING) {
        snprintf(message, capacity,
                 "Game hooks disabled; a target hook could not be fully rolled back and will be released when the game exits or the payload restarts");
        pthread_mutex_unlock(&g_toggle_lock);
        return 0;
    }
    snprintf(message, capacity, "Game hooks disabled");
    pthread_mutex_unlock(&g_toggle_lock);
    return 0;
}

int game_hooks_worker_active(void) {
    return __atomic_load_n(&g_hooks_thread_started, __ATOMIC_ACQUIRE) ? 1 : 0;
}

int game_hooks_json(char *out, size_t n) {
    if (!out || n < 4) return -1;
    pthread_mutex_lock(&g_lock);
    GameHookSettings settings = g_settings;
    int w = snprintf(out, n,
        "{\"policy\":%d,\"audio\":%d,\"hap_ports\":%u,\"spk_ports\":%u,\"a_calls\":%llu,\"a_muted\":%llu,\"hap_l\":%u,\"hap_r\":%u,"
        "\"mode\":%d,\"owner\":%d,\"input\":%d,\"vibration\":%d,\"title\":\"%s\",\"state\":%d,\"reads\":%llu,\"merged\":%llu,"
        "\"vcalls\":%llu,\"large\":%u,\"small\":%u,\"why\":\"",
        game_hooks_worker_active(), settings.audio_on, g.st.n_hap, g.st.n_spk, (unsigned long long)g.st.a_calls, (unsigned long long)g.st.a_muted,
        g.st.hap_l, g.st.hap_r,
        settings.mode, g_owner, settings.input_on, settings.vibe_on, g.title, g.state, (unsigned long long)g.st.in_calls,
        (unsigned long long)g.st.in_merged, (unsigned long long)g.st.vcalls, g.st.vlarge, g.st.vsmall);
    for (const char *p = g.why; *p && w > 0 && (size_t)w < n - 4; p++)
        if (*p != '"' && *p != '\\' && (unsigned char)*p >= 0x20) out[w++] = *p;
    if (w > 0 && (size_t)w < n - 3) { out[w++] = '"'; out[w++] = '}'; out[w] = 0; }
    pthread_mutex_unlock(&g_lock);
    return w;
}
