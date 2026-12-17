/* YTMusicRadio.asi - GTA IV (32-bit) YouTube Music phone player overlay.
 *
 * GTA IV is a 32-bit process and innertube.dll is x86-64, so all YouTube
 * Music work happens in ytm-helper.exe (64-bit, folder YTMusicRadio\).
 * This plugin only draws a phone-shaped overlay (Direct3D 9 Present hook),
 * captures keys while the phone is open, and talks to the helper over a
 * named pipe. No ScriptHook dependency. Audio plays outside the game
 * mixer (not positional); turn the car radio off manually.
 *
 * Test build v0.2.3 - not verified in-game by the author. See README. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>
#include <tlhelp32.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include "proto.h"

#define PIPE_NAME "\\\\.\\pipe\\YTMusicRadioPipe-v1"
#define MAX_ITEMS 100
#define MAX_QUEUE 200
#define MAX_HISTORY 50
#define MAX_LYRICS 500

typedef struct {
    char id[64];
    char title[256];
    char subtitle[256];
} Item;

enum Screen {
    SCR_MAIN, SCR_NOW, SCR_SEARCH, SCR_LIST, SCR_PLAYLIST_MENU,
    SCR_LYRICS, SCR_SETTINGS
};
enum ListKind { LK_NONE, LK_SEARCH, LK_RADIO, LK_PLAYLIST, LK_CHARTS, LK_SEARCHPL };

static HMODULE g_self;
static char g_asi_dir[MAX_PATH];
static char g_data_dir[MAX_PATH];   /* folder containing helper/config/log */
static char g_helper_path[MAX_PATH];
static char g_log_path[MAX_PATH];
static CRITICAL_SECTION g_lock;     /* guards UI state below */
static CRITICAL_SECTION g_send_lock;
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static volatile int g_connected;
static volatile int g_want_reconnect;

/* config */
static int g_toggle_vk = VK_F6;
static char g_toggle_name[32] = "F6";
static int g_volume = 80;
static char g_config_playlist[128] = "";
static float g_phone_scale = 1.0f;

/* UI state (guarded by g_lock) */
static int g_open;
static enum Screen g_screen = SCR_MAIN;
static int g_main_sel;
static char g_status[256] = "";     /* transient info/error line */
static int g_status_err;
static int g_loading;
static char g_loading_what[64] = "";

static Item g_items[MAX_ITEMS];
static int g_item_count;
static int g_item_sel;
static enum ListKind g_list_kind = LK_NONE;
static char g_list_title[128] = "";
static enum Screen g_list_back = SCR_MAIN;

static char g_query[128] = "";
static char g_searched_query[128] = "";
static int g_search_has_results;

static Item g_queue[MAX_QUEUE];
static int g_queue_count;
static int g_queue_idx = -1;
static Item g_history[MAX_HISTORY];
static int g_history_count;
static int g_radio_pending;         /* radio list requested to extend queue */
static char g_radio_for[64] = "";

static Item g_current;              /* now playing (id empty = none) */
static int g_playing;
static int g_pos_ms, g_dur_ms;
static int g_now_focus;             /* 0 prev 1 play/pause 2 next 3 volume */
static int g_settings_sel;

static char g_lyrics[MAX_LYRICS][256];
/* synced (syllable/word) lyrics from helper providers */
#define MAX_SYNC_LINES 220
#define MAX_SYNC_WORDS 48
typedef struct { int start_ms, end_ms; char text[64]; } SyncWord;
typedef struct { int start_ms, end_ms, nwords; SyncWord words[MAX_SYNC_WORDS]; } SyncLine;
static SyncLine g_sync[MAX_SYNC_LINES];
static int g_sync_count;
static char g_sync_for[64] = "";
static char g_sync_provider[64] = "";
static SyncLine g_sync_rx[MAX_SYNC_LINES];
static int g_sync_rx_count;
static char g_sync_rx_for[64] = "";
static char g_sync_rx_provider[64] = "";
static DWORD g_pos_tick; /* GetTickCount when g_pos_ms was set */
static int g_lyrics_count;
static int g_lyrics_scroll;
static char g_lyrics_for[64] = "";

/* ------------------------------------------------------------------ log */
static void logf_(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    SYSTEMTIME st;
    FILE *f;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    GetLocalTime(&st);
    f = fopen(g_log_path[0] ? g_log_path : "YTMusicRadio.log", "a");
    if (f) {
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                st.wSecond, st.wMilliseconds, msg);
        fclose(f);
    }
}
#define LOG(...) logf_(__VA_ARGS__)

/* --------------------------------------------------------------- config */
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t'))
        s[--n] = '\0';
    memmove(s, s + strspn(s, " \t"), strlen(s + strspn(s, " \t")) + 1);
}

static int parse_vk(const char *s, char *name_out, size_t cap)
{
    int i;
    if ((s[0] == 'F' || s[0] == 'f') && s[1]) {
        i = atoi(s + 1);
        if (i >= 1 && i <= 24) {
            snprintf(name_out, cap, "F%d", i);
            return VK_F1 + i - 1;
        }
    }
    if (s[0] && !s[1]) {
        char c = s[0];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        snprintf(name_out, cap, "%c", c);
        return c;
    }
    i = atoi(s);
    if (i > 0 && i < 256) {
        snprintf(name_out, cap, "VK%d", i);
        return i;
    }
    return 0;
}

static int file_exists(const char *path)
{
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void find_data_dir(void)
{
    char cand[MAX_PATH], exe[MAX_PATH], *slash;
    /* 1: <asi_dir>\YTMusicRadio  2: <asi_dir>\..\YTMusicRadio (plugins\)
       3: <game exe dir>\YTMusicRadio */
    snprintf(cand, sizeof(cand), "%s\\YTMusicRadio\\ytm-helper.exe", g_asi_dir);
    if (file_exists(cand)) {
        snprintf(g_data_dir, sizeof(g_data_dir), "%s\\YTMusicRadio", g_asi_dir);
        goto done;
    }
    snprintf(cand, sizeof(cand), "%s\\..\\YTMusicRadio\\ytm-helper.exe", g_asi_dir);
    if (file_exists(cand)) {
        snprintf(g_data_dir, sizeof(g_data_dir), "%s\\..\\YTMusicRadio", g_asi_dir);
        goto done;
    }
    GetModuleFileNameA(NULL, exe, sizeof(exe));
    slash = strrchr(exe, '\\');
    if (slash) *slash = '\0';
    snprintf(cand, sizeof(cand), "%s\\YTMusicRadio\\ytm-helper.exe", exe);
    if (file_exists(cand)) {
        snprintf(g_data_dir, sizeof(g_data_dir), "%s\\YTMusicRadio", exe);
        goto done;
    }
    /* not found: default to <asi_dir>\YTMusicRadio for log/config paths */
    snprintf(g_data_dir, sizeof(g_data_dir), "%s\\YTMusicRadio", g_asi_dir);
done:
    snprintf(g_helper_path, sizeof(g_helper_path), "%s\\ytm-helper.exe", g_data_dir);
    snprintf(g_log_path, sizeof(g_log_path), "%s\\YTMusicRadio.log", g_data_dir);
}

static void load_config(void)
{
    char path[MAX_PATH], line[512];
    FILE *f;
    snprintf(path, sizeof(path), "%s\\config.ini", g_data_dir);
    f = fopen(path, "r");
    if (!f) {
        LOG("config not found at %s, using defaults", path);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char *eq, *key, *val;
        trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#' || line[0] == '[')
            continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        key = line; val = eq + 1;
        trim(key); trim(val);
        if (_stricmp(key, "toggle_key") == 0) {
            int vk = parse_vk(val, g_toggle_name, sizeof(g_toggle_name));
            if (vk) g_toggle_vk = vk;
        } else if (_stricmp(key, "volume") == 0) {
            g_volume = atoi(val);
            if (g_volume < 0) g_volume = 0;
            if (g_volume > 100) g_volume = 100;
        } else if (_stricmp(key, "playlist_id") == 0) {
            proto_sanitize(g_config_playlist, sizeof(g_config_playlist), val);
        } else if (_stricmp(key, "phone_scale") == 0) {
            int v = atoi(val);
            if (v >= 50 && v <= 200) g_phone_scale = v / 100.0f;
        }
    }
    fclose(f);
    LOG("config: toggle=%s volume=%d playlist_id=%s scale=%.2f",
        g_toggle_name, g_volume,
        g_config_playlist[0] ? g_config_playlist : "(none)", g_phone_scale);
}

/* ------------------------------------------------------------ pipe send */
/* Commands are queued to a sender thread: the game (window/render)
   threads must never block on a pipe write. */
#define SEND_QUEUE_MAX 32
static char g_send_queue[SEND_QUEUE_MAX][1024];
static int g_send_head, g_send_tail;
static CRITICAL_SECTION g_sendq_lock;
static HANDLE g_send_event;

static int send_cmd(const char *cmd)
{
    EnterCriticalSection(&g_sendq_lock);
    int next = (g_send_tail + 1) % SEND_QUEUE_MAX;
    if (next == g_send_head) {
        LeaveCriticalSection(&g_sendq_lock);
        LOG("send queue full, dropping cmd=%.40s", cmd);
        return 0;
    }
    snprintf(g_send_queue[g_send_tail], sizeof(g_send_queue[0]),
             "%s", cmd);
    g_send_tail = next;
    LeaveCriticalSection(&g_sendq_lock);
    if (g_send_event)
        SetEvent(g_send_event);
    return 1;
}

static DWORD WINAPI sender_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        char cmd[1024];
        DWORD written = 0;
        size_t len;
        int ok = 0, have = 0;
        EnterCriticalSection(&g_sendq_lock);
        if (g_send_head != g_send_tail) {
            snprintf(cmd, sizeof(cmd), "%s", g_send_queue[g_send_head]);
            g_send_head = (g_send_head + 1) % SEND_QUEUE_MAX;
            have = 1;
        }
        LeaveCriticalSection(&g_sendq_lock);
        if (!have) {
            WaitForSingleObject(g_send_event, 1000);
            continue;
        }
        len = strlen(cmd);
        LOG("pipe sending: %.60s", cmd);
        EnterCriticalSection(&g_send_lock);
        if (g_pipe != INVALID_HANDLE_VALUE && g_connected) {
            /* Overlapped handle: a synchronous handle serializes the
               pending ReadFile in pipe_thread against this WriteFile
               and deadlocks (that was the search freeze). */
            OVERLAPPED ov;
            HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
            memset(&ov, 0, sizeof(ov));
            ov.hEvent = ev;
            if (WriteFile(g_pipe, cmd, (DWORD)len, &written, &ov)) {
                ok = written == len;
            } else if (GetLastError() == ERROR_IO_PENDING) {
                if (WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0 &&
                    GetOverlappedResult(g_pipe, &ov, &written, FALSE))
                    ok = written == len;
                else {
                    LOG("pipe write timeout cmd=%.40s", cmd);
                    CancelIoEx(g_pipe, &ov);
                    GetOverlappedResult(g_pipe, &ov, &written, TRUE);
                }
            }
            if (ev) CloseHandle(ev);
            if (!ok)
                LOG("pipe write failed err=%lu cmd=%.40s",
                    GetLastError(), cmd);
        } else {
            LOG("pipe send skipped, not connected cmd=%.40s", cmd);
        }
        LeaveCriticalSection(&g_send_lock);
        LOG("pipe sent ok=%d written=%lu cmd=%.40s", ok,
            (unsigned long)written, cmd);
        if (!ok) {
            EnterCriticalSection(&g_lock);
            snprintf(g_status, sizeof(g_status),
                     "Helper tidak terhubung. Coba lagi / cek log.");
            g_status_err = 1;
            g_loading = 0;
            LeaveCriticalSection(&g_lock);
            g_want_reconnect = 1;
        }
    }
    return 0;
}

static void set_status(const char *msg, int is_err)
{
    EnterCriticalSection(&g_lock);
    snprintf(g_status, sizeof(g_status), "%s", msg);
    g_status_err = is_err;
    LeaveCriticalSection(&g_lock);
}

/* ------------------------------------------------------------- playback */
static void play_item_locked(const Item *it); /* fwd */

static void request_radio_locked(const char *video_id)
{
    char cmd[256];
    if (!video_id[0])
        return;
    snprintf(g_radio_for, sizeof(g_radio_for), "%s", video_id);
    g_radio_pending = 1;
    snprintf(cmd, sizeof(cmd), "RADIO\t%s\n", video_id);
    /* send after unlocking would be nicer; pipe writes are small */
    LeaveCriticalSection(&g_lock);
    send_cmd(cmd);
    EnterCriticalSection(&g_lock);
}

/* caller holds g_lock */
static void play_item_locked(const Item *it)
{
    char cmd[1024], title[256], sub[256];
    if (g_current.id[0] && strcmp(g_current.id, it->id) != 0 &&
        g_history_count < MAX_HISTORY)
        g_history[g_history_count++] = g_current;
    g_current = *it;
    if (strcmp(g_sync_for, it->id) != 0)
        g_sync_count = 0;
    g_playing = 0;
    g_pos_ms = 0;
    g_dur_ms = 0;
    g_loading = 1;
    snprintf(g_loading_what, sizeof(g_loading_what), "Memuat lagu");
    proto_sanitize(title, sizeof(title), it->title);
    proto_sanitize(sub, sizeof(sub), it->subtitle);
    snprintf(cmd, sizeof(cmd), "PLAY\t%s\t%s\t%s\n", it->id, title, sub);
    LOG("play %s %s", it->id, title);
    LeaveCriticalSection(&g_lock);
    send_cmd(cmd);
    EnterCriticalSection(&g_lock);
}

/* caller holds g_lock; returns 1 if a next track was started */
static int play_next_locked(void)
{
    if (g_queue_idx + 1 < g_queue_count) {
        g_queue_idx++;
        play_item_locked(&g_queue[g_queue_idx]);
        return 1;
    }
    if (g_current.id[0] && !g_radio_pending) {
        request_radio_locked(g_current.id);
        g_loading = 1;
        snprintf(g_loading_what, sizeof(g_loading_what), "Mencari radio");
        return 1; /* radio list arrival will start playback if queue empty */
    }
    return 0;
}

static void play_prev_locked(void)
{
    if (g_history_count > 0) {
        Item it = g_history[--g_history_count];
        /* avoid re-pushing current into history */
        g_current.id[0] = '\0';
        play_item_locked(&it);
    } else if (g_queue_idx > 0) {
        g_queue_idx--;
        play_item_locked(&g_queue[g_queue_idx]);
    } else {
        snprintf(g_status, sizeof(g_status), "Tidak ada lagu sebelumnya.");
        g_status_err = 0;
    }
}

/* start playback from the visible list at index sel, queue = whole list */
static void play_from_list_locked(int sel)
{
    int i;
    if (sel < 0 || sel >= g_item_count)
        return;
    g_queue_count = g_item_count > MAX_QUEUE ? MAX_QUEUE : g_item_count;
    for (i = 0; i < g_queue_count; i++)
        g_queue[i] = g_items[i];
    g_queue_idx = sel;
    play_item_locked(&g_queue[sel]);
    request_radio_locked(g_queue[sel].id); /* extend queue when list ends */
    g_screen = SCR_NOW;
    g_now_focus = 1;
}

/* -------------------------------------------------------- pipe receiving */
static Item g_rx_items[MAX_ITEMS];
static int g_rx_count;
static enum ListKind g_rx_kind;
static char g_rx_echo[256];
static int g_rx_lyrics;
static char g_rx_lyrics_for[64];

static enum ListKind kind_from_name(const char *s)
{
    if (!strcmp(s, "search")) return LK_SEARCH;
    if (!strcmp(s, "searchpl")) return LK_SEARCHPL;
    if (!strcmp(s, "playlist")) return LK_PLAYLIST;
    if (!strcmp(s, "radio")) return LK_RADIO;
    if (!strcmp(s, "charts")) return LK_CHARTS;
    return LK_NONE;
}

static void handle_list_end_locked(int count)
{
    int i;
    (void)count;
    g_loading = 0;
    if (g_rx_kind == LK_RADIO && g_radio_pending) {
        /* radio continuation: append to queue, or start playing if the
           queue ran dry (auto-next waiting on radio) */
        int added = 0;
        g_radio_pending = 0;
        for (i = 0; i < g_rx_count && g_queue_count < MAX_QUEUE; i++) {
            int j, dup = 0;
            for (j = 0; j < g_queue_count; j++)
                if (!strcmp(g_queue[j].id, g_rx_items[i].id)) { dup = 1; break; }
            if (!dup && strcmp(g_rx_items[i].id, g_current.id) != 0) {
                g_queue[g_queue_count++] = g_rx_items[i];
                added++;
            }
        }
        LOG("radio: %d items, %d appended to queue (now %d)",
            g_rx_count, added, g_queue_count);
        if (g_queue_idx + 1 < g_queue_count && !g_playing &&
            g_pos_ms == 0 && g_current.id[0] &&
            g_queue_idx >= 0 && g_queue_idx + 1 == g_queue_count - added) {
            /* was waiting at end of queue */
        }
        if (!g_playing && g_dur_ms > 0 && g_pos_ms >= g_dur_ms - 500 &&
            g_queue_idx + 1 < g_queue_count) {
            g_queue_idx++;
            play_item_locked(&g_queue[g_queue_idx]);
        }
        /* if user explicitly opened Radio menu, also show the list */
        if (g_screen == SCR_LIST && g_list_kind == LK_RADIO) {
            memcpy(g_items, g_rx_items, sizeof(Item) * g_rx_count);
            g_item_count = g_rx_count;
            g_item_sel = 0;
        }
        return;
    }
    memcpy(g_items, g_rx_items, sizeof(Item) * g_rx_count);
    g_item_count = g_rx_count;
    g_item_sel = 0;
    g_list_kind = g_rx_kind;
    if (g_rx_kind == LK_SEARCH) {
        g_search_has_results = 1;
        g_screen = SCR_SEARCH;
    } else if (g_rx_kind == LK_SEARCHPL) {
        snprintf(g_list_title, sizeof(g_list_title), "Playlist: %s", g_rx_echo);
        g_list_back = SCR_PLAYLIST_MENU;
        g_screen = SCR_LIST;
    } else if (g_rx_kind == LK_PLAYLIST) {
        snprintf(g_list_title, sizeof(g_list_title), "Playlist");
        g_screen = SCR_LIST;
    } else if (g_rx_kind == LK_CHARTS) {
        snprintf(g_list_title, sizeof(g_list_title), "Tangga Lagu");
        g_list_back = SCR_MAIN;
        g_screen = SCR_LIST;
    } else if (g_rx_kind == LK_RADIO) {
        snprintf(g_list_title, sizeof(g_list_title), "Radio");
        g_list_back = SCR_MAIN;
        g_screen = SCR_LIST;
    }
    if (g_item_count == 0) {
        snprintf(g_status, sizeof(g_status), "Tidak ada hasil.");
        g_status_err = 0;
    } else {
        g_status[0] = '\0';
    }
}

static void handle_line(char *line)
{
    char *f[8];
    int n = proto_split(line, f, 8);
    if (n < 1)
        return;
    EnterCriticalSection(&g_lock);
    if (!strcmp(f[0], "PONG")) {
        LOG("helper PONG");
    } else if (!strcmp(f[0], "ERR")) {
        g_loading = 0;
        g_radio_pending = 0;
        snprintf(g_status, sizeof(g_status), "%s", n > 1 ? f[1] : "Error");
        g_status_err = 1;
        LOG("helper ERR: %s", g_status);
    } else if (!strcmp(f[0], "LIST_BEGIN") && n >= 2) {
        LOG("list begin kind=%s", f[1]);
        g_rx_kind = kind_from_name(f[1]);
        g_rx_count = 0;
        g_rx_lyrics = 0;
        snprintf(g_rx_echo, sizeof(g_rx_echo), "%s", n > 2 ? f[2] : "");
    } else if (!strcmp(f[0], "ITEM") && n >= 4) {
        if (g_rx_count < MAX_ITEMS) {
            Item *it = &g_rx_items[g_rx_count++];
            proto_sanitize(it->id, sizeof(it->id), f[1]);
            proto_sanitize(it->title, sizeof(it->title), f[2]);
            proto_sanitize(it->subtitle, sizeof(it->subtitle), f[3]);
        }
    } else if (!strcmp(f[0], "LIST_END")) {
        LOG("list end kind=%d items=%d", (int)g_rx_kind, g_rx_count);
        handle_list_end_locked(n > 1 ? atoi(f[1]) : g_rx_count);
    } else if (!strcmp(f[0], "LYRICS_BEGIN")) {
        g_rx_lyrics = 1;
        g_lyrics_count = 0;
        snprintf(g_rx_lyrics_for, sizeof(g_rx_lyrics_for), "%s",
                 n > 1 ? f[1] : "");
    } else if (!strcmp(f[0], "LINE")) {
        if (g_rx_lyrics && g_lyrics_count < MAX_LYRICS)
            proto_sanitize(g_lyrics[g_lyrics_count++],
                           sizeof(g_lyrics[0]), n > 1 ? f[1] : "");
    } else if (!strcmp(f[0], "LYRICS_END")) {
        g_rx_lyrics = 0;
        g_loading = 0;
        snprintf(g_lyrics_for, sizeof(g_lyrics_for), "%s", g_rx_lyrics_for);
        g_lyrics_scroll = 0;
        g_screen = SCR_LYRICS;
        if (g_lyrics_count == 0) {
            snprintf(g_status, sizeof(g_status), "Lirik tidak tersedia.");
            g_status_err = 0;
        }
    } else if (!strcmp(f[0], "SYNC_BEGIN")) {
        g_sync_rx_count = 0;
        snprintf(g_sync_rx_provider, sizeof(g_sync_rx_provider), "%s",
                 n > 1 ? f[1] : "");
        snprintf(g_sync_rx_for, sizeof(g_sync_rx_for), "%s",
                 n > 2 ? f[2] : "");
    } else if (!strcmp(f[0], "SLINE") && n >= 3) {
        if (g_sync_rx_count < MAX_SYNC_LINES) {
            SyncLine *l = &g_sync_rx[g_sync_rx_count++];
            l->start_ms = atoi(f[1]);
            l->end_ms = atoi(f[2]);
            l->nwords = 0;
        }
    } else if (!strcmp(f[0], "SWORD") && n >= 4) {
        if (g_sync_rx_count > 0) {
            SyncLine *l = &g_sync_rx[g_sync_rx_count - 1];
            if (l->nwords < MAX_SYNC_WORDS) {
                SyncWord *w = &l->words[l->nwords++];
                w->start_ms = atoi(f[1]);
                w->end_ms = atoi(f[2]);
                proto_sanitize(w->text, sizeof(w->text), f[3]);
            }
        }
    } else if (!strcmp(f[0], "SYNC_END")) {
        memcpy(g_sync, g_sync_rx, sizeof(SyncLine) * g_sync_rx_count);
        g_sync_count = g_sync_rx_count;
        snprintf(g_sync_for, sizeof(g_sync_for), "%s", g_sync_rx_for);
        snprintf(g_sync_provider, sizeof(g_sync_provider), "%s",
                 g_sync_rx_provider);
        LOG("synced lyrics: %d lines provider=%s for=%s",
            g_sync_count, g_sync_provider, g_sync_for);
    } else if (!strcmp(f[0], "LOADING")) {
        g_loading = 1;
        snprintf(g_loading_what, sizeof(g_loading_what), "Memuat lagu");
    } else if (!strcmp(f[0], "STATE") && n >= 5) {
        /* ignore stale STATE from a track we already switched away from */
        if (!f[4][0] || !g_current.id[0] ||
            strcmp(g_current.id, f[4]) == 0) {
            g_playing = atoi(f[1]);
            g_pos_ms = atoi(f[2]);
            g_dur_ms = atoi(f[3]);
            g_pos_tick = GetTickCount();
            if (f[4][0] && !g_current.id[0])
                proto_sanitize(g_current.id, sizeof(g_current.id), f[4]);
            if (n > 5 && f[5][0])
                proto_sanitize(g_current.title, sizeof(g_current.title), f[5]);
            if (n > 6 && f[6][0])
                proto_sanitize(g_current.subtitle,
                               sizeof(g_current.subtitle), f[6]);
            if (g_playing)
                g_loading = 0;
        }
    } else if (!strcmp(f[0], "ENDED") &&
               (n < 2 || !g_current.id[0] ||
                strcmp(g_current.id, f[1]) == 0)) {
        LOG("track ended %s, auto-next", n > 1 ? f[1] : "?");
        g_playing = 0;
        if (g_dur_ms > 0)
            g_pos_ms = g_dur_ms;
        if (!play_next_locked()) {
            snprintf(g_status, sizeof(g_status), "Antrean selesai.");
            g_status_err = 0;
        }
    }
    LeaveCriticalSection(&g_lock);
}

static void spawn_helper(void)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmd[MAX_PATH + 32];
    if (!file_exists(g_helper_path)) {
        LOG("helper not found at %s", g_helper_path);
        set_status("ytm-helper.exe tidak ditemukan. Cek folder YTMusicRadio.", 1);
        return;
    }
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    snprintf(cmd, sizeof(cmd), "\"%s\"", g_helper_path);
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                       NULL, g_data_dir, &si, &pi)) {
        LOG("helper spawned pid=%lu", pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        LOG("CreateProcess helper failed err=%lu", GetLastError());
        set_status("Gagal menjalankan helper. Cek log.", 1);
    }
}

static DWORD WINAPI pipe_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        HANDLE pipe;
        int tries;
        /* connect, spawning helper on first failure */
        pipe = INVALID_HANDLE_VALUE;
        for (tries = 0; tries < 50; tries++) {
            pipe = CreateFileA(PIPE_NAME, GENERIC_READ | GENERIC_WRITE,
                               0, NULL, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, NULL);
            if (pipe != INVALID_HANDLE_VALUE)
                break;
            if (tries == 0)
                spawn_helper();
            if (GetLastError() == ERROR_PIPE_BUSY)
                WaitNamedPipeA(PIPE_NAME, 1000);
            else
                Sleep(200);
        }
        if (pipe == INVALID_HANDLE_VALUE) {
            LOG("pipe connect failed err=%lu, retry in 5s", GetLastError());
            set_status("Helper tidak terhubung. Cek log YTMusicRadio.", 1);
            Sleep(5000);
            continue;
        }
        EnterCriticalSection(&g_send_lock);
        g_pipe = pipe;
        g_connected = 1;
        LeaveCriticalSection(&g_send_lock);
        LOG("pipe connected");
        {
            char cmd[64];
            snprintf(cmd, sizeof(cmd), "VOLUME\t%d\n", g_volume);
            send_cmd("PING\n");
            send_cmd(cmd);
        }
        /* read loop */
        {
            static char buf[65536];
            size_t used = 0;
            HANDLE rev = CreateEventA(NULL, TRUE, FALSE, NULL);
            for (;;) {
                DWORD read = 0;
                char *nl;
                OVERLAPPED rov;
                memset(&rov, 0, sizeof(rov));
                rov.hEvent = rev;
                ResetEvent(rev);
                if (!ReadFile(pipe, buf + used,
                              sizeof(buf) - 1 - (DWORD)used,
                              &read, &rov)) {
                    if (GetLastError() != ERROR_IO_PENDING ||
                        !GetOverlappedResult(pipe, &rov, &read, TRUE)) {
                        LOG("pipe read ended err=%lu", GetLastError());
                        break;
                    }
                }
                if (read == 0) {
                    LOG("pipe read ended (0 bytes)");
                    break;
                }
                used += read;
                buf[used] = '\0';
                while ((nl = strchr(buf, '\n')) != NULL) {
                    size_t linelen = (size_t)(nl - buf);
                    char line[8192];
                    if (linelen >= sizeof(line))
                        linelen = sizeof(line) - 1;
                    memcpy(line, buf, linelen);
                    line[linelen] = '\0';
                    memmove(buf, nl + 1, used - (size_t)(nl - buf) - 1);
                    used -= (size_t)(nl - buf) + 1;
                    buf[used] = '\0';
                    handle_line(line);
                }
                if (used >= sizeof(buf) - 1)
                    used = 0; /* overlong garbage; resync */
            }
        }
        EnterCriticalSection(&g_send_lock);
        g_connected = 0;
        g_pipe = INVALID_HANDLE_VALUE;
        LeaveCriticalSection(&g_send_lock);
        CloseHandle(pipe);
        EnterCriticalSection(&g_lock);
        g_playing = 0;
        g_loading = 0;
        snprintf(g_status, sizeof(g_status),
                 "Helper terputus. Membuka lagi...");
        g_status_err = 1;
        LeaveCriticalSection(&g_lock);
        Sleep(1000);
    }
    return 0;
}

/* ------------------------------------------------------------- D3D9 hook */
typedef HRESULT (WINAPI *PresentFn)(IDirect3DDevice9 *, const RECT *,
                                    const RECT *, HWND, const RGNDATA *);
typedef HRESULT (WINAPI *ResetFn)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
static PresentFn g_orig_present;
static ResetFn g_orig_reset;
static IDirect3DTexture9 *g_font_tex;
static int g_font_ready;
static int g_font_tried;
static int g_hook_installed;

/* font atlas: codepoints 32..255, 16 cols, cell 48x40, Tahoma 30px */
#define ATLAS_COLS 16
#define ATLAS_ROWS 14
#define CELL_W 48
#define CELL_H 40
#define ATLAS_W (ATLAS_COLS * CELL_W)
#define ATLAS_H (ATLAS_ROWS * CELL_H)
static int g_glyph_w[224];

static void release_font(void)
{
    if (g_font_tex) {
        IDirect3DTexture9_Release(g_font_tex);
        g_font_tex = NULL;
    }
    g_font_ready = 0;
    g_font_tried = 0;
}

static int build_font(IDirect3DDevice9 *dev)
{
    HDC dc;
    HBITMAP bmp;
    BITMAPINFO bi;
    DWORD *bits = NULL;
    HFONT font, old_font;
    D3DLOCKED_RECT lr;
    int i;
    HRESULT hr;

    dc = CreateCompatibleDC(NULL);
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = ATLAS_W;
    bi.bmiHeader.biHeight = -ATLAS_H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!bmp || !bits) {
        LOG("font DIB failed err=%lu", GetLastError());
        DeleteDC(dc);
        return 0;
    }
    SelectObject(dc, bmp);
    memset(bits, 0, ATLAS_W * ATLAS_H * 4);
    font = CreateFontW(-30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       DEFAULT_PITCH, L"Tahoma");
    old_font = (HFONT)SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    for (i = 0; i < 224; i++) {
        WCHAR ch = (WCHAR)(32 + i);
        SIZE sz;
        int x = (i % ATLAS_COLS) * CELL_W;
        int y = (i / ATLAS_COLS) * CELL_H;
        TextOutW(dc, x + 2, y + 2, &ch, 1);
        if (GetTextExtentPoint32W(dc, &ch, 1, &sz))
            g_glyph_w[i] = sz.cx > CELL_W - 4 ? CELL_W - 4 : sz.cx;
        else
            g_glyph_w[i] = 16;
    }
    if (g_glyph_w[0] < 8)
        g_glyph_w[0] = 10; /* space */
    SelectObject(dc, old_font);
    DeleteObject(font);
    GdiFlush();

    hr = IDirect3DDevice9_CreateTexture(dev, ATLAS_W, ATLAS_H, 1, 0,
                                        D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                        &g_font_tex, NULL);
    if (FAILED(hr)) {
        LOG("CreateTexture font failed hr=0x%08lx", (unsigned long)hr);
        DeleteObject(bmp);
        DeleteDC(dc);
        return 0;
    }
    hr = IDirect3DTexture9_LockRect(g_font_tex, 0, &lr, NULL, 0);
    if (SUCCEEDED(hr)) {
        int y;
        for (y = 0; y < ATLAS_H; y++) {
            DWORD *dst = (DWORD *)((BYTE *)lr.pBits + y * lr.Pitch);
            int x;
            for (x = 0; x < ATLAS_W; x++) {
                DWORD px = bits[y * ATLAS_W + x];
                unsigned int a = px & 0xFF; /* gray = alpha */
                dst[x] = (a << 24) | 0x00FFFFFF;
            }
        }
        IDirect3DTexture9_UnlockRect(g_font_tex, 0);
        g_font_ready = 1;
        LOG("font atlas ready");
    } else {
        LOG("font LockRect failed hr=0x%08lx", (unsigned long)hr);
        release_font();
    }
    DeleteObject(bmp);
    DeleteDC(dc);
    return g_font_ready;
}

typedef struct {
    float x, y, z, rhw;
    DWORD color;
    float u, v;
} Vertex;
#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)

static IDirect3DDevice9 *g_dev;
static Vertex g_verts[4096];
static int g_vert_count;
static int g_verts_textured;

static void flush_verts(void)
{
    if (g_vert_count >= 3) {
        IDirect3DDevice9_SetTexture(g_dev, 0,
            g_verts_textured ? (IDirect3DBaseTexture9 *)g_font_tex : NULL);
        if (g_verts_textured) {
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        } else {
            /* no texture bound: take diffuse directly, do not rely on
               the driver treating a missing texture as white */
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            IDirect3DDevice9_SetTextureStageState(g_dev, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
        }
        IDirect3DDevice9_DrawPrimitiveUP(g_dev, D3DPT_TRIANGLELIST,
                                         g_vert_count / 3, g_verts,
                                         sizeof(Vertex));
    }
    g_vert_count = 0;
}

static void push_quad(float x, float y, float w, float h, DWORD color,
                      float u0, float v0, float u1, float v1, int textured)
{
    Vertex *v;
    if (g_vert_count + 6 > 4096 || textured != g_verts_textured)
        flush_verts();
    g_verts_textured = textured;
    v = &g_verts[g_vert_count];
    v[0] = (Vertex){x, y, 0, 1, color, u0, v0};
    v[1] = (Vertex){x + w, y, 0, 1, color, u1, v0};
    v[2] = (Vertex){x, y + h, 0, 1, color, u0, v1};
    v[3] = (Vertex){x + w, y, 0, 1, color, u1, v0};
    v[4] = (Vertex){x + w, y + h, 0, 1, color, u1, v1};
    v[5] = (Vertex){x, y + h, 0, 1, color, u0, v1};
    g_vert_count += 6;
}

static void draw_rect(float x, float y, float w, float h, DWORD color)
{
    push_quad(x, y, w, h, color, 0, 0, 0, 0, 0);
}

/* text height in px; returns width drawn. max_w clips with ".." */
static float text_width(const char *s, float height)
{
    float scale = height / 30.0f, w = 0;
    while (*s) {
        unsigned int cp;
        int adv = proto_utf8_next(s, &cp);
        if (cp < 32 || cp > 255) cp = '?';
        w += g_glyph_w[cp - 32] * scale;
        s += adv;
    }
    return w;
}

static float draw_text(float x, float y, float height, DWORD color,
                       const char *s, float max_w)
{
    float scale = height / 30.0f, cx = x;
    float dotw;
    if (!g_font_ready)
        return 0;
    dotw = text_width("..", height);
    int clipped = max_w > 0 && text_width(s, height) > max_w;
    while (*s) {
        unsigned int cp;
        int adv = proto_utf8_next(s, &cp);
        int idx;
        float gw;
        if (cp < 32 || cp > 255) cp = '?';
        idx = (int)cp - 32;
        gw = g_glyph_w[idx] * scale;
        if (clipped && cx - x + gw + dotw > max_w) {
            /* draw ".." and stop */
            const char *dots = "..";
            while (*dots) {
                int di = *dots - 32;
                float u0 = (float)((di % ATLAS_COLS) * CELL_W + 2) / ATLAS_W;
                float v0 = (float)((di / ATLAS_COLS) * CELL_H + 2) / ATLAS_H;
                float u1 = u0 + (float)g_glyph_w[di] / ATLAS_W;
                float v1 = v0 + 34.0f / ATLAS_H;
                push_quad(cx, y, g_glyph_w[di] * scale, 34 * scale,
                          color, u0, v0, u1, v1, 1);
                cx += g_glyph_w[di] * scale;
                dots++;
            }
            break;
        }
        {
            float u0 = (float)((idx % ATLAS_COLS) * CELL_W + 2) / ATLAS_W;
            float v0 = (float)((idx / ATLAS_COLS) * CELL_H + 2) / ATLAS_H;
            float u1 = u0 + (float)g_glyph_w[idx] / ATLAS_W;
            float v1 = v0 + 34.0f / ATLAS_H;
            if (cp != ' ')
                push_quad(cx, y, gw, 34 * scale, color, u0, v0, u1, v1, 1);
        }
        cx += gw;
        s += adv;
    }
    return cx - x;
}

/* ------------------------------------------------------------ phone UI */
#define COL_BODY   0xF2111114
#define COL_SCREEN 0xF20B0F0C
#define COL_HEAD   0xF21A1A1E
#define COL_RED    0xFFFF0033
#define COL_SEL    0xF23A0A14
#define COL_TEXT   0xFFF2F2F2
#define COL_DIM    0xFF9AA0A6
#define COL_GREEN  0xFF7DFF8A
#define COL_BAR    0xFF333338

static void fmt_time(char *out, size_t cap, int ms)
{
    if (ms < 0) ms = 0;
    snprintf(out, cap, "%d:%02d", ms / 60000, (ms / 1000) % 60);
}

/* draw list rows inside screen rect; returns nothing */
static void draw_items(float sx, float sy, float sw, float row_h,
                       float font_h, int max_rows)
{
    int i, start = 0;
    if (g_item_sel >= max_rows)
        start = g_item_sel - max_rows + 1;
    if (g_item_count == 0 && !g_loading) {
        draw_text(sx + 14, sy + 10, font_h, COL_DIM, "(kosong)", sw - 28);
        return;
    }
    for (i = 0; i < max_rows && start + i < g_item_count; i++) {
        int idx = start + i;
        float ry = sy + i * row_h;
        Item *it = &g_items[idx];
        int is_current = g_current.id[0] &&
                         strcmp(g_current.id, it->id) == 0;
        if (idx == g_item_sel)
            draw_rect(sx + 6, ry + 2, sw - 12, row_h - 4, COL_SEL);
        if (is_current)
            draw_text(sx + 12, ry + row_h * 0.22f, font_h * 0.8f,
                      COL_RED, g_playing ? ">" : "||", 30);
        draw_text(sx + 36, ry + 4, font_h, COL_TEXT, it->title, sw - 50);
        if (it->subtitle[0])
            draw_text(sx + 36, ry + 4 + font_h + 2, font_h * 0.72f,
                      COL_DIM, it->subtitle, sw - 50);
    }
}

static void draw_phone(float W, float H)
{
    float s, pw, ph, px, py, sx, sy, sw, sh;
    float font_h, small_h, row_h;
    SYSTEMTIME st;
    char clockbuf[16];
    const char *title = "YouTube Music";
    int max_rows;

    s = (H / 1080.0f) * g_phone_scale;
    if (s < 0.45f) s = 0.45f;
    pw = 360 * s;
    ph = 600 * s;
    if (ph > H * 0.94f) {
        float k = (H * 0.94f) / ph;
        pw *= k; ph *= k; s *= k;
    }
    px = W - pw - 36 * s;
    py = H - ph - 28 * s;
    sx = px + 14 * s;
    sy = py + 46 * s;
    sw = pw - 28 * s;
    sh = ph - 46 * s - 40 * s;
    font_h = 21 * s;
    small_h = 16 * s;
    row_h = 52 * s;

    /* body + screen */
    draw_rect(px, py, pw, ph, COL_BODY);
    draw_rect(px, py, pw, 3 * s, COL_RED);
    draw_rect(sx, sy, sw, sh, COL_SCREEN);
    /* speaker slit */
    draw_rect(px + pw / 2 - 30 * s, py + 16 * s, 60 * s, 5 * s, COL_BAR);
    /* header */
    draw_rect(sx, sy, sw, 40 * s, COL_HEAD);
    GetLocalTime(&st);
    snprintf(clockbuf, sizeof(clockbuf), "%02d:%02d", st.wHour, st.wMinute);
    switch (g_screen) {
    case SCR_NOW: title = "Sekarang Diputar"; break;
    case SCR_SEARCH: title = "Cari"; break;
    case SCR_LIST: title = g_list_title; break;
    case SCR_PLAYLIST_MENU: title = "Playlist"; break;
    case SCR_LYRICS: title = "Lirik"; break;
    case SCR_SETTINGS: title = "Pengaturan"; break;
    default: title = "YouTube Music"; break;
    }
    draw_text(sx + 12 * s, sy + 8 * s, font_h, COL_TEXT, title,
              sw - 90 * s);
    draw_text(sx + sw - text_width(clockbuf, small_h) - 12 * s,
              sy + 11 * s, small_h, COL_DIM, clockbuf, 80 * s);
    if (!g_connected)
        draw_rect(sx + sw - 14 * s, sy + 44 * s, 8 * s, 8 * s, COL_RED);

    {
        float cy = sy + 48 * s;          /* content top */
        float ch = sh - 48 * s;          /* content height */
        max_rows = (int)(ch / row_h);
        if (max_rows < 3) max_rows = 3;

        if (g_screen == SCR_MAIN) {
            static const char *menu[] = {
                "Sekarang Diputar", "Cari", "Radio", "Playlist",
                "Tangga Lagu", "Lirik", "Pengaturan"
            };
            int i;
            for (i = 0; i < 7; i++) {
                float ry = cy + i * row_h;
                if (i == g_main_sel)
                    draw_rect(sx + 6, ry + 2, sw - 12, row_h - 4, COL_SEL);
                draw_text(sx + 16 * s, ry + row_h * 0.26f, font_h,
                          COL_TEXT, menu[i], sw - 32 * s);
            }
            if (g_current.id[0]) {
                float by = sy + sh - 64 * s;
                draw_rect(sx + 6, by, sw - 12, 58 * s, COL_HEAD);
                draw_text(sx + 14 * s, by + 6 * s, small_h, COL_RED,
                          g_playing ? "> Diputar" : "|| Jeda", sw - 28 * s);
                draw_text(sx + 14 * s, by + 28 * s, font_h, COL_TEXT,
                          g_current.title, sw - 28 * s);
            }
        } else if (g_screen == SCR_NOW) {
            float y = cy + 10 * s;
            if (!g_current.id[0]) {
                draw_text(sx + 14 * s, y, font_h, COL_DIM,
                          "Belum ada lagu.", sw - 28 * s);
                draw_text(sx + 14 * s, y + 34 * s, small_h, COL_DIM,
                          "Cari lagu dulu dari menu Cari.", sw - 28 * s);
            } else {
                char t1[16], t2[16], line[300];
                draw_text(sx + 14 * s, y, font_h * 1.15f, COL_TEXT,
                          g_current.title, sw - 28 * s);
                draw_text(sx + 14 * s, y + 40 * s, small_h, COL_DIM,
                          g_current.subtitle, sw - 28 * s);
                /* progress */
                y += 96 * s;
                draw_rect(sx + 14 * s, y, sw - 28 * s, 6 * s, COL_BAR);
                if (g_dur_ms > 0) {
                    float frac = (float)g_pos_ms / (float)g_dur_ms;
                    if (frac > 1) frac = 1;
                    draw_rect(sx + 14 * s, y, (sw - 28 * s) * frac,
                              6 * s, COL_RED);
                }
                fmt_time(t1, sizeof(t1), g_pos_ms);
                fmt_time(t2, sizeof(t2), g_dur_ms);
                draw_text(sx + 14 * s, y + 12 * s, small_h, COL_DIM, t1, 80 * s);
                draw_text(sx + sw - 14 * s - text_width(t2, small_h),
                          y + 12 * s, small_h, COL_DIM, t2, 80 * s);
                /* controls */
                y += 58 * s;
                {
                    const char *ctl[3];
                    float cw = (sw - 28 * s) / 3;
                    int i;
                    ctl[0] = "<<";
                    ctl[1] = g_loading ? "..." : (g_playing ? "||" : ">");
                    ctl[2] = ">>";
                    for (i = 0; i < 3; i++) {
                        float bx = sx + 14 * s + i * cw;
                        if (g_now_focus == i)
                            draw_rect(bx + 4, y, cw - 8, 46 * s, COL_SEL);
                        draw_text(bx + (cw - text_width(ctl[i], font_h * 1.2f)) / 2,
                                  y + 8 * s, font_h * 1.2f, COL_TEXT,
                                  ctl[i], cw);
                    }
                }
                /* volume */
                y += 66 * s;
                if (g_now_focus == 3)
                    draw_rect(sx + 10 * s, y - 4 * s, sw - 20 * s,
                              44 * s, COL_SEL);
                snprintf(line, sizeof(line), "Volume %d%%", g_volume);
                draw_text(sx + 14 * s, y, font_h, COL_TEXT, line, sw - 28 * s);
                draw_rect(sx + 14 * s, y + 32 * s, sw - 28 * s, 5 * s, COL_BAR);
                draw_rect(sx + 14 * s, y + 32 * s,
                          (sw - 28 * s) * g_volume / 100.0f, 5 * s, COL_GREEN);
            }
        } else if (g_screen == SCR_SEARCH) {
            float iy = cy + 4 * s;
            char shown[160];
            draw_rect(sx + 8 * s, iy, sw - 16 * s, 42 * s, COL_HEAD);
            snprintf(shown, sizeof(shown), "%s%s", g_query,
                     (GetTickCount() / 500) % 2 ? "_" : "");
            if (g_query[0])
                draw_text(sx + 16 * s, iy + 9 * s, font_h, COL_TEXT,
                          shown, sw - 32 * s);
            else
                draw_text(sx + 16 * s, iy + 9 * s, font_h, COL_DIM,
                          "Ketik judul lagu...", sw - 32 * s);
            if (g_search_has_results)
                draw_items(sx, iy + 52 * s, sw, row_h, font_h,
                           (int)((ch - 52 * s) / row_h));
            else
                draw_text(sx + 14 * s, iy + 64 * s, small_h, COL_DIM,
                          "Enter = cari", sw - 28 * s);
        } else if (g_screen == SCR_LIST) {
            draw_items(sx, cy, sw, row_h, font_h, max_rows);
        } else if (g_screen == SCR_PLAYLIST_MENU) {
            const char *opts[3];
            int n = 0, i;
            opts[n++] = "Cari playlist";
            if (g_config_playlist[0])
                opts[n++] = "Playlist dari config.ini";
            for (i = 0; i < n; i++) {
                float ry = cy + i * row_h;
                if (i == g_item_sel)
                    draw_rect(sx + 6, ry + 2, sw - 12, row_h - 4, COL_SEL);
                draw_text(sx + 16 * s, ry + row_h * 0.26f, font_h,
                          COL_TEXT, opts[i], sw - 32 * s);
            }
            draw_text(sx + 14 * s, cy + n * row_h + 16 * s, small_h,
                      COL_DIM, "Atau isi playlist_id di config.ini",
                      sw - 28 * s);
        } else if (g_screen == SCR_LYRICS) {
            float lh = 30 * s;
            int rows = (int)(ch / lh), i;
            if (g_lyrics_count == 0 && !g_loading)
                draw_text(sx + 14 * s, cy + 10 * s, font_h, COL_DIM,
                          "(tidak ada lirik)", sw - 28 * s);
            for (i = 0; i < rows && g_lyrics_scroll + i < g_lyrics_count; i++)
                draw_text(sx + 14 * s, cy + i * lh, font_h * 0.9f,
                          COL_TEXT, g_lyrics[g_lyrics_scroll + i],
                          sw - 28 * s);
        } else if (g_screen == SCR_SETTINGS) {
            char line[256];
            int i;
            const char *labels[3];
            labels[0] = "Volume";
            labels[1] = "Sambung ulang helper";
            labels[2] = "Tentang";
            for (i = 0; i < 3; i++) {
                float ry = cy + i * row_h;
                if (i == g_settings_sel)
                    draw_rect(sx + 6, ry + 2, sw - 12, row_h - 4, COL_SEL);
                if (i == 0)
                    snprintf(line, sizeof(line), "Volume: %d%%  < >",
                             g_volume);
                else
                    snprintf(line, sizeof(line), "%s", labels[i]);
                draw_text(sx + 16 * s, ry + row_h * 0.26f, font_h,
                          COL_TEXT, line, sw - 32 * s);
            }
            {
                float y = cy + 3 * row_h + 18 * s;
                snprintf(line, sizeof(line), "Helper: %s",
                         g_connected ? "terhubung" : "TIDAK terhubung");
                draw_text(sx + 14 * s, y, small_h,
                          g_connected ? COL_GREEN : COL_RED, line, sw - 28 * s);
                snprintf(line, sizeof(line), "Tombol HP: %s (config.ini)",
                         g_toggle_name);
                draw_text(sx + 14 * s, y + 28 * s, small_h, COL_DIM,
                          line, sw - 28 * s);
                draw_text(sx + 14 * s, y + 56 * s, small_h, COL_DIM,
                          "YTMusicRadio v0.2.3 test build", sw - 28 * s);
                draw_text(sx + 14 * s, y + 84 * s, small_h, COL_DIM,
                          "Radio mobil matikan manual ya.", sw - 28 * s);
            }
        }

        /* status / loading line */
        if (g_loading) {
            char line[128];
            snprintf(line, sizeof(line), "%s...", g_loading_what);
            draw_text(sx + 14 * s, sy + sh - 34 * s, small_h, COL_GREEN,
                      line, sw - 28 * s);
        } else if (g_status[0]) {
            draw_text(sx + 14 * s, sy + sh - 34 * s, small_h,
                      g_status_err ? COL_RED : COL_DIM, g_status,
                      sw - 28 * s);
        }
    }

    /* footer hints */
    {
        char hint[128];
        snprintf(hint, sizeof(hint), "Enter Pilih  Bksp Kembali  %s Tutup",
                 g_toggle_name);
        draw_text(px + (pw - text_width(hint, small_h)) / 2,
                  py + ph - 30 * s, small_h, COL_DIM, hint, pw - 16 * s);
    }
    flush_verts();
}

static volatile int g_subclassed_fwd;
#define g_subclassed g_subclassed_fwd

typedef HRESULT (WINAPI *SwapPresentFn)(IDirect3DSwapChain9 *,
                                        const RECT *, const RECT *,
                                        HWND, const RGNDATA *, DWORD);
static SwapPresentFn g_orig_swap_present;
static int g_present_logged;


/* ------------------------------------------------ mini player + lyrics */
static int display_pos_ms(void)
{
    int pos = g_pos_ms;
    if (g_playing && g_pos_tick)
        pos += (int)(GetTickCount() - g_pos_tick);
    if (g_dur_ms > 0 && pos > g_dur_ms)
        pos = g_dur_ms;
    return pos < 0 ? 0 : pos;
}

static int mini_visible(void)
{
    return g_current.id[0] && (g_playing || g_pos_ms > 0 || g_loading);
}

/* current synced line index for pos, or -1 */
static int sync_line_at(int pos)
{
    int i, cur = -1;
    if (!g_sync_count || strcmp(g_sync_for, g_current.id) != 0)
        return -1;
    for (i = 0; i < g_sync_count; i++) {
        if (pos >= g_sync[i].start_ms)
            cur = i;
        else
            break;
    }
    if (cur >= 0 && pos > g_sync[cur].end_ms + 4000)
        return -1; /* long instrumental gap */
    return cur;
}

/* Draw one synced line word-by-word with the Minilyrics "wave" effect:
   active word rises on a sine arc (dy = -sin(p*pi)*amp), sung words
   bright, upcoming dim. Wraps inside max_w. Returns height used. */
static DWORD lerp_color(DWORD a, DWORD b, float p)
{
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    int r = ar + (int)((br - ar) * p);
    int g = ag + (int)((bg - ag) * p);
    int bl = ab + (int)((bb - ab) * p);
    return 0xFF000000 | (r << 16) | (g << 8) | bl;
}

/* Minilyrics-Android "wave" effect, ported 1:1 from Lyrics.kt
   EffectRender.forEffect + LyricsView.drawWord (Catppuccin Mocha
   default theme): dy = -sin(p*pi) * 4dp, active word colour lerps
   theme.active -> theme.karaoke by progress, sung = karaoke colour,
   upcoming = active colour, dark halo copy offset underneath.
   Syllable text carries its own trailing space where a word ends. */
#define COL_LYR_ACTIVE  0xFFCDD6F4
#define COL_LYR_KARAOKE 0xFFCBA6F7
#define COL_LYR_SIDE    0xFFA6ADC8
static float draw_sync_line(float x, float y, float max_w, float font_h,
                            const SyncLine *l, int pos, int active_line)
{
    float cx = x, cy = y, line_h = font_h + 6;
    int i;
    for (i = 0; i < l->nwords; i++) {
        const SyncWord *w = &l->words[i];
        float ww = text_width(w->text, font_h);
        DWORD col;
        float dy = 0;
        if (cx > x && cx + ww > x + max_w) {
            cx = x;
            cy += line_h;
        }
        if (!active_line) {
            col = COL_LYR_SIDE;
        } else if (pos >= w->end_ms) {
            col = COL_LYR_KARAOKE;
        } else if (pos >= w->start_ms) {
            float span = (float)(w->end_ms - w->start_ms);
            float pr = span > 0 ? (pos - w->start_ms) / span : 1.0f;
            if (pr < 0) pr = 0;
            if (pr > 1) pr = 1;
            /* wave: -sin(p*pi)*4dp, 4dp at 30sp font in Minilyrics */
            dy = -(float)sin(pr * 3.14159265) * font_h * (4.0f / 30.0f);
            col = lerp_color(COL_LYR_ACTIVE, COL_LYR_KARAOKE, pr);
        } else {
            col = COL_LYR_ACTIVE;
        }
        /* halo: dark offset copy, alpha 170 (drawHaloText) */
        draw_text(cx + 1.5f, cy + dy + 1.5f, font_h, 0xAA000000,
                  w->text, max_w);
        draw_text(cx, cy + dy, font_h, col, w->text, max_w);
        cx += ww;
    }
    return (cy - y) + line_h;
}

static void draw_mini(float W, float H)
{
    float pw = 360, px = W - pw - 16, py = 16;
    float pad = 12, inner = pw - pad * 2;
    float title_h = 19, sub_h = 15, lyr_h = 18;
    float panel_h = pad + title_h + 3 + sub_h + 8 + 5 + 4 + 14 + pad;
    int pos = display_pos_ms();
    int cur = sync_line_at(pos);
    char tbuf[64], t1[16], t2[16];
    float y;
    (void)H;
    if (cur >= 0)
        panel_h += 10 + (lyr_h + 6) * 3; /* current (wrap) + next */
    draw_rect(px, py, pw, panel_h, 0xD8111114);
    draw_rect(px, py, pw, 3, COL_RED);
    y = py + pad;
    draw_text(px + pad, y, title_h, COL_TEXT,
              g_current.title[0] ? g_current.title : "(tanpa judul)",
              inner - 34);
    draw_text(px + pw - pad - 26, y, title_h,
              g_playing ? COL_GREEN : COL_DIM,
              g_loading ? "..." : (g_playing ? ">" : "||"), 30);
    y += title_h + 3;
    if (g_current.subtitle[0]) {
        char sub[256];
        char *bp;
        snprintf(sub, sizeof(sub), "%s", g_current.subtitle);
        while ((bp = strstr(sub, "\xE2\x80\xA2")) != NULL) {
            *bp = '-';
            memmove(bp + 1, bp + 3, strlen(bp + 3) + 1);
        }
        draw_text(px + pad, y, sub_h, COL_DIM, sub, inner);
    }
    y += sub_h + 8;
    /* progress */
    draw_rect(px + pad, y, inner, 5, COL_BAR);
    if (g_dur_ms > 0) {
        float frac = (float)pos / (float)g_dur_ms;
        if (frac > 1) frac = 1;
        draw_rect(px + pad, y, inner * frac, 5, COL_RED);
    }
    y += 5 + 4;
    fmt_time(t1, sizeof(t1), pos);
    fmt_time(t2, sizeof(t2), g_dur_ms);
    snprintf(tbuf, sizeof(tbuf), "%s / %s", t1, t2);
    draw_text(px + pad, y, 14, COL_DIM, tbuf, inner);
    y += 14;
    if (cur >= 0) {
        y += 10;
        y += draw_sync_line(px + pad, y, inner, lyr_h,
                            &g_sync[cur], pos, 1);
        if (cur + 1 < g_sync_count)
            draw_sync_line(px + pad, y, inner, lyr_h * 0.85f,
                           &g_sync[cur + 1], pos, 0);
    }
}

/* Manual save/restore of exactly the state we touch. A D3DSBT_ALL
   state block every frame is heavy and has been seen to upset some
   engines; this is the standard overlay approach. */
typedef struct {
    IDirect3DSurface9 *rt;
    D3DVIEWPORT9 vp;
    RECT scissor;
    DWORD fvf;
    IDirect3DVertexShader9 *vs;
    IDirect3DPixelShader9 *ps;
    IDirect3DBaseTexture9 *tex;
    DWORD rs[16];
    DWORD tss[6];
    DWORD samp[2];
} SavedState;
static const D3DRENDERSTATETYPE k_rs[] = {
    D3DRS_SCISSORTESTENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND,
    D3DRS_DESTBLEND, D3DRS_ZENABLE, D3DRS_LIGHTING, D3DRS_CULLMODE,
    D3DRS_FOGENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE,
    D3DRS_COLORWRITEENABLE, D3DRS_ZWRITEENABLE, D3DRS_BLENDOP,
    D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA,
    D3DRS_DESTBLENDALPHA
};
static const D3DTEXTURESTAGESTATETYPE k_tss[] = {
    D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_COLORARG2,
    D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2
};

static void draw_overlay(IDirect3DDevice9 *dev)
{
    IDirect3DSurface9 *bb = NULL;
    D3DSURFACE_DESC desc;
    D3DVIEWPORT9 vp;
    SavedState sv;
    int i;
    static LARGE_INTEGER last_draw;
    LARGE_INTEGER now, freq;

    if (!g_open && !mini_visible())
        return;
    /* device Present and swapchain Present can both fire for one frame */
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (last_draw.QuadPart &&
        (now.QuadPart - last_draw.QuadPart) * 1000000 / freq.QuadPart < 2000)
        return;
    last_draw = now;

    EnterCriticalSection(&g_lock);
    g_dev = dev;
    g_vert_count = 0;
    g_verts_textured = 0;
    if (!g_font_ready && !g_font_tried) {
        g_font_tried = 1;
        build_font(dev);
    }
    if (FAILED(IDirect3DDevice9_GetBackBuffer(dev, 0, 0,
                                              D3DBACKBUFFER_TYPE_MONO,
                                              &bb)) || !bb) {
        if (!g_present_logged) {
            g_present_logged = 1;
            LOG("Present: GetBackBuffer FAILED");
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    IDirect3DSurface9_GetDesc(bb, &desc);
    if (!g_present_logged) {
        D3DVIEWPORT9 cur;
        g_present_logged = 1;
        memset(&cur, 0, sizeof(cur));
        IDirect3DDevice9_GetViewport(dev, &cur);
        LOG("Present drawing: backbuffer %lux%lu fmt=%d, game viewport "
            "%lu,%lu %lux%lu, font_ready=%d",
            (unsigned long)desc.Width, (unsigned long)desc.Height,
            (int)desc.Format, (unsigned long)cur.X, (unsigned long)cur.Y,
            (unsigned long)cur.Width, (unsigned long)cur.Height,
            g_font_ready);
    }

    /* save */
    memset(&sv, 0, sizeof(sv));
    IDirect3DDevice9_GetRenderTarget(dev, 0, &sv.rt);
    IDirect3DDevice9_GetViewport(dev, &sv.vp);
    IDirect3DDevice9_GetScissorRect(dev, &sv.scissor);
    IDirect3DDevice9_GetFVF(dev, &sv.fvf);
    IDirect3DDevice9_GetVertexShader(dev, &sv.vs);
    IDirect3DDevice9_GetPixelShader(dev, &sv.ps);
    IDirect3DDevice9_GetTexture(dev, 0, &sv.tex);
    for (i = 0; i < 16; i++)
        IDirect3DDevice9_GetRenderState(dev, k_rs[i], &sv.rs[i]);
    for (i = 0; i < 6; i++)
        IDirect3DDevice9_GetTextureStageState(dev, 0, k_tss[i], &sv.tss[i]);
    IDirect3DDevice9_GetSamplerState(dev, 0, D3DSAMP_MINFILTER, &sv.samp[0]);
    IDirect3DDevice9_GetSamplerState(dev, 0, D3DSAMP_MAGFILTER, &sv.samp[1]);

    /* set ours: real backbuffer, full viewport, fixed-function */
    IDirect3DDevice9_SetRenderTarget(dev, 0, bb);
    vp.X = 0; vp.Y = 0;
    vp.Width = desc.Width; vp.Height = desc.Height;
    vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
    IDirect3DDevice9_SetViewport(dev, &vp);
    IDirect3DDevice9_SetVertexShader(dev, NULL);
    IDirect3DDevice9_SetPixelShader(dev, NULL);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_BLENDOP, D3DBLENDOP_ADD);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE,
                                   D3DCOLORWRITEENABLE_RED |
                                   D3DCOLORWRITEENABLE_GREEN |
                                   D3DCOLORWRITEENABLE_BLUE |
                                   D3DCOLORWRITEENABLE_ALPHA);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    IDirect3DDevice9_SetFVF(dev, FVF);
    if (mini_visible())
        draw_mini((float)desc.Width, (float)desc.Height);
    if (g_open)
        draw_phone((float)desc.Width, (float)desc.Height);
    flush_verts(); /* last text batch (time/lyrics) when phone closed */

    /* restore */
    for (i = 0; i < 16; i++)
        IDirect3DDevice9_SetRenderState(dev, k_rs[i], sv.rs[i]);
    for (i = 0; i < 6; i++)
        IDirect3DDevice9_SetTextureStageState(dev, 0, k_tss[i], sv.tss[i]);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, sv.samp[0]);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, sv.samp[1]);
    IDirect3DDevice9_SetTexture(dev, 0, sv.tex);
    IDirect3DDevice9_SetVertexShader(dev, sv.vs);
    IDirect3DDevice9_SetPixelShader(dev, sv.ps);
    IDirect3DDevice9_SetFVF(dev, sv.fvf);
    IDirect3DDevice9_SetScissorRect(dev, &sv.scissor);
    IDirect3DDevice9_SetViewport(dev, &sv.vp);
    if (sv.rt)
        IDirect3DDevice9_SetRenderTarget(dev, 0, sv.rt);
    if (sv.tex) IDirect3DBaseTexture9_Release(sv.tex);
    if (sv.vs) IDirect3DVertexShader9_Release(sv.vs);
    if (sv.ps) IDirect3DPixelShader9_Release(sv.ps);
    if (sv.rt) IDirect3DSurface9_Release(sv.rt);
    IDirect3DSurface9_Release(bb);
    LeaveCriticalSection(&g_lock);
}

static HRESULT WINAPI hook_present(IDirect3DDevice9 *dev, const RECT *src,
                                   const RECT *dst, HWND win,
                                   const RGNDATA *dirty)
{
    if (!g_subclassed) {
        /* fallback if window subclass failed: poll toggle key only */
        static int was_down;
        int down = (GetAsyncKeyState(g_toggle_vk) & 0x8000) != 0;
        if (down && !was_down) {
            EnterCriticalSection(&g_lock);
            g_open = !g_open;
            LeaveCriticalSection(&g_lock);
        }
        was_down = down;
    }
    draw_overlay(dev);
    return g_orig_present(dev, src, dst, win, dirty);
}

static HRESULT WINAPI hook_swap_present(IDirect3DSwapChain9 *sc,
                                        const RECT *src, const RECT *dst,
                                        HWND win, const RGNDATA *dirty,
                                        DWORD flags)
{
    IDirect3DDevice9 *dev = NULL;
    if (SUCCEEDED(IDirect3DSwapChain9_GetDevice(sc, &dev)) && dev) {
        draw_overlay(dev);
        IDirect3DDevice9_Release(dev);
    }
    return g_orig_swap_present(sc, src, dst, win, dirty, flags);
}

static HRESULT WINAPI hook_reset(IDirect3DDevice9 *dev,
                                 D3DPRESENT_PARAMETERS *pp)
{
    HRESULT hr;
    /* font texture is MANAGED pool, survives Reset; drop anyway to be safe
       against device change, rebuilt lazily in Present */
    release_font();
    hr = g_orig_reset(dev, pp);
    LOG("Reset hr=0x%08lx", (unsigned long)hr);
    return hr;
}

static int install_d3d_hook(void)
{
    IDirect3D9 *d3d;
    IDirect3DDevice9 *dev = NULL;
    D3DPRESENT_PARAMETERS pp;
    WNDCLASSA wc;
    HWND hwnd;
    void **vtable;
    DWORD old_protect;

    d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        LOG("Direct3DCreate9 failed");
        return 0;
    }
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = g_self;
    wc.lpszClassName = "YTMusicRadioDummy";
    RegisterClassA(&wc);
    hwnd = CreateWindowExA(0, wc.lpszClassName, "ytm", WS_POPUP,
                           0, 0, 16, 16, NULL, NULL, g_self, NULL);
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    if (FAILED(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT,
                                       D3DDEVTYPE_HAL, hwnd,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING,
                                       &pp, &dev)) || !dev) {
        LOG("dummy CreateDevice failed");
        IDirect3D9_Release(d3d);
        if (hwnd) DestroyWindow(hwnd);
        return 0;
    }
    vtable = *(void ***)dev;
    g_orig_present = (PresentFn)vtable[17];
    g_orig_reset = (ResetFn)vtable[16];
    if (!VirtualProtect(&vtable[16], sizeof(void *) * 2,
                        PAGE_READWRITE, &old_protect)) {
        LOG("VirtualProtect vtable failed err=%lu", GetLastError());
        IDirect3DDevice9_Release(dev);
        IDirect3D9_Release(d3d);
        if (hwnd) DestroyWindow(hwnd);
        return 0;
    }
    vtable[17] = (void *)hook_present;
    vtable[16] = (void *)hook_reset;
    VirtualProtect(&vtable[16], sizeof(void *) * 2, old_protect, &old_protect);
    /* Some engines present via the swapchain instead of the device;
       hook that too (draw_overlay dedupes same-frame double calls). */
    {
        IDirect3DSwapChain9 *sc = NULL;
        if (SUCCEEDED(IDirect3DDevice9_GetSwapChain(dev, 0, &sc)) && sc) {
            void **sv = *(void ***)sc;
            DWORD sop;
            g_orig_swap_present = (SwapPresentFn)sv[3];
            if (VirtualProtect(&sv[3], sizeof(void *),
                               PAGE_READWRITE, &sop)) {
                sv[3] = (void *)hook_swap_present;
                VirtualProtect(&sv[3], sizeof(void *), sop, &sop);
                LOG("D3D9 swapchain Present hook installed present=%p",
                    (void *)g_orig_swap_present);
            } else {
                LOG("swapchain vtable VirtualProtect failed err=%lu",
                    GetLastError());
            }
            /* keep dummy swapchain alive like the dummy device */
        } else {
            LOG("dummy GetSwapChain failed; device Present hook only");
        }
    }
    /* keep dummy device alive: its vtable is shared with the game device */
    LOG("D3D9 hook installed present=%p reset=%p",
        (void *)g_orig_present, (void *)g_orig_reset);
    g_hook_installed = 1;
    (void)hwnd;
    return 1;
}

/* ---------------------------------------------------------------- input */
static int g_search_playlist_mode;
static WNDPROC g_orig_wndproc;
static HWND g_game_hwnd;
static volatile int g_subclassed;

static void send_cmd_locked(const char *cmd)
{
    LeaveCriticalSection(&g_lock);
    send_cmd(cmd);
    EnterCriticalSection(&g_lock);
}

static void set_volume_locked(int v)
{
    char cmd[64];
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    g_volume = v;
    snprintf(cmd, sizeof(cmd), "VOLUME\t%d\n", v);
    send_cmd_locked(cmd);
}

static void open_list_loading_locked(enum ListKind kind, const char *title,
                                     enum Screen back)
{
    g_list_kind = kind;
    snprintf(g_list_title, sizeof(g_list_title), "%s", title);
    g_list_back = back;
    g_item_count = 0;
    g_item_sel = 0;
    g_loading = 1;
    snprintf(g_loading_what, sizeof(g_loading_what), "Memuat");
    g_status[0] = '\0';
    g_screen = SCR_LIST;
}

/* caller holds g_lock */
static void main_menu_action_locked(int sel)
{
    char cmd[512];
    switch (sel) {
    case 0:
        g_screen = SCR_NOW;
        g_now_focus = 1;
        break;
    case 1:
        g_search_playlist_mode = 0;
        g_screen = SCR_SEARCH;
        break;
    case 2: /* Radio */
        if (!g_current.id[0]) {
            snprintf(g_status, sizeof(g_status),
                     "Putar lagu dulu, radio mengikuti lagu itu.");
            g_status_err = 0;
            break;
        }
        open_list_loading_locked(LK_RADIO, "Radio", SCR_MAIN);
        g_radio_pending = 1;
        snprintf(cmd, sizeof(cmd), "RADIO\t%s\n", g_current.id);
        send_cmd_locked(cmd);
        break;
    case 3:
        g_item_sel = 0;
        g_screen = SCR_PLAYLIST_MENU;
        break;
    case 4: /* Charts */
        open_list_loading_locked(LK_CHARTS, "Tangga Lagu", SCR_MAIN);
        send_cmd_locked("CHARTS\n");
        break;
    case 5: /* Lyrics */
        if (!g_current.id[0]) {
            snprintf(g_status, sizeof(g_status), "Belum ada lagu diputar.");
            g_status_err = 0;
            break;
        }
        if (strcmp(g_lyrics_for, g_current.id) == 0 && g_lyrics_count > 0) {
            g_lyrics_scroll = 0;
            g_screen = SCR_LYRICS;
        } else {
            g_loading = 1;
            snprintf(g_loading_what, sizeof(g_loading_what), "Memuat lirik");
            snprintf(cmd, sizeof(cmd), "LYRICS\t%s\n", g_current.id);
            send_cmd_locked(cmd);
        }
        break;
    case 6:
        g_settings_sel = 0;
        g_screen = SCR_SETTINGS;
        break;
    }
}

static void go_back_locked(void)
{
    switch (g_screen) {
    case SCR_MAIN:
        g_open = 0;
        break;
    case SCR_LIST:
        g_screen = g_list_back;
        break;
    case SCR_SEARCH:
        g_screen = g_search_playlist_mode ? SCR_PLAYLIST_MENU : SCR_MAIN;
        break;
    default:
        g_screen = SCR_MAIN;
        break;
    }
}

/* caller holds g_lock; vk = virtual key */
static void handle_key_locked(int vk)
{
    char cmd[512];
    g_status[0] = '\0';
    g_status_err = 0;

    if (vk == VK_ESCAPE) {
        go_back_locked();
        return;
    }
    /* global transport keys (not while typing search) */
    if (g_screen != SCR_SEARCH) {
        if (vk == VK_SPACE) {
            send_cmd_locked("TOGGLE\n");
            return;
        }
        if (vk == 'N') {
            if (!play_next_locked())
                snprintf(g_status, sizeof(g_status), "Antrean habis.");
            return;
        }
        if (vk == 'P') {
            play_prev_locked();
            return;
        }
    }

    switch (g_screen) {
    case SCR_MAIN:
        if (vk == VK_UP)
            g_main_sel = (g_main_sel + 6) % 7;
        else if (vk == VK_DOWN)
            g_main_sel = (g_main_sel + 1) % 7;
        else if (vk == VK_RETURN)
            main_menu_action_locked(g_main_sel);
        else if (vk == VK_BACK)
            g_open = 0;
        break;

    case SCR_NOW:
        if (vk == VK_LEFT) {
            if (g_now_focus == 3) set_volume_locked(g_volume - 5);
            else if (g_now_focus > 0) g_now_focus--;
        } else if (vk == VK_RIGHT) {
            if (g_now_focus == 3) set_volume_locked(g_volume + 5);
            else if (g_now_focus < 2) g_now_focus++;
        } else if (vk == VK_DOWN) {
            g_now_focus = 3;
        } else if (vk == VK_UP) {
            if (g_now_focus == 3) g_now_focus = 1;
        } else if (vk == VK_RETURN) {
            if (g_now_focus == 0) play_prev_locked();
            else if (g_now_focus == 1) send_cmd_locked("TOGGLE\n");
            else if (g_now_focus == 2) {
                if (!play_next_locked())
                    snprintf(g_status, sizeof(g_status), "Antrean habis.");
            }
        } else if (vk == VK_BACK)
            g_screen = SCR_MAIN;
        break;

    case SCR_SEARCH:
        if (vk == VK_UP) {
            if (g_item_sel > 0) g_item_sel--;
        } else if (vk == VK_DOWN) {
            if (g_item_sel + 1 < g_item_count) g_item_sel++;
        } else if (vk == VK_RETURN) {
            if (g_search_has_results && g_item_count > 0 &&
                strcmp(g_query, g_searched_query) == 0) {
                play_from_list_locked(g_item_sel);
            } else if (g_query[0]) {
                char q[128];
                proto_sanitize(q, sizeof(q), g_query);
                snprintf(g_searched_query, sizeof(g_searched_query),
                         "%s", g_query);
                g_loading = 1;
                snprintf(g_loading_what, sizeof(g_loading_what), "Mencari");
                g_item_count = 0;
                g_item_sel = 0;
                snprintf(cmd, sizeof(cmd), "%s\t%s\n",
                         g_search_playlist_mode ? "SEARCHPL" : "SEARCH", q);
                LOG("search sent: %s", q);
                send_cmd_locked(cmd);
            }
        } else if (vk == VK_BACK) {
            if (g_query[0])
                proto_utf8_pop(g_query);
            else
                go_back_locked();
        }
        break;

    case SCR_LIST:
        if (vk == VK_UP) {
            if (g_item_sel > 0) g_item_sel--;
        } else if (vk == VK_DOWN) {
            if (g_item_sel + 1 < g_item_count) g_item_sel++;
        } else if (vk == VK_PRIOR) {
            g_item_sel -= 8;
            if (g_item_sel < 0) g_item_sel = 0;
        } else if (vk == VK_NEXT) {
            g_item_sel += 8;
            if (g_item_sel >= g_item_count)
                g_item_sel = g_item_count > 0 ? g_item_count - 1 : 0;
        } else if (vk == VK_RETURN && g_item_count > 0) {
            if (g_list_kind == LK_SEARCHPL) {
                char id[64];
                snprintf(id, sizeof(id), "%s", g_items[g_item_sel].id);
                open_list_loading_locked(LK_PLAYLIST, "Playlist",
                                         SCR_PLAYLIST_MENU);
                snprintf(cmd, sizeof(cmd), "PLAYLIST\t%s\n", id);
                send_cmd_locked(cmd);
            } else {
                play_from_list_locked(g_item_sel);
            }
        } else if (vk == VK_BACK)
            go_back_locked();
        break;

    case SCR_PLAYLIST_MENU: {
        int n = g_config_playlist[0] ? 2 : 1;
        if (vk == VK_UP)
            g_item_sel = (g_item_sel + n - 1) % n;
        else if (vk == VK_DOWN)
            g_item_sel = (g_item_sel + 1) % n;
        else if (vk == VK_RETURN) {
            if (g_item_sel == 0) {
                g_search_playlist_mode = 1;
                g_search_has_results = 0;
                g_item_count = 0;
                g_query[0] = '\0';
                g_searched_query[0] = '\0';
                g_screen = SCR_SEARCH;
            } else {
                open_list_loading_locked(LK_PLAYLIST, "Playlist",
                                         SCR_PLAYLIST_MENU);
                snprintf(cmd, sizeof(cmd), "PLAYLIST\t%s\n",
                         g_config_playlist);
                send_cmd_locked(cmd);
            }
        } else if (vk == VK_BACK)
            g_screen = SCR_MAIN;
        break;
    }

    case SCR_LYRICS:
        if (vk == VK_UP && g_lyrics_scroll > 0)
            g_lyrics_scroll--;
        else if (vk == VK_DOWN &&
                 g_lyrics_scroll + 1 < g_lyrics_count)
            g_lyrics_scroll++;
        else if (vk == VK_NEXT)
            g_lyrics_scroll += 10;
        else if (vk == VK_PRIOR) {
            g_lyrics_scroll -= 10;
            if (g_lyrics_scroll < 0) g_lyrics_scroll = 0;
        } else if (vk == VK_BACK)
            g_screen = SCR_MAIN;
        if (g_lyrics_scroll >= g_lyrics_count && g_lyrics_count > 0)
            g_lyrics_scroll = g_lyrics_count - 1;
        break;

    case SCR_SETTINGS:
        if (vk == VK_UP)
            g_settings_sel = (g_settings_sel + 2) % 3;
        else if (vk == VK_DOWN)
            g_settings_sel = (g_settings_sel + 1) % 3;
        else if (vk == VK_LEFT && g_settings_sel == 0)
            set_volume_locked(g_volume - 5);
        else if (vk == VK_RIGHT && g_settings_sel == 0)
            set_volume_locked(g_volume + 5);
        else if (vk == VK_RETURN && g_settings_sel == 1) {
            g_want_reconnect = 1;
            if (g_connected)
                send_cmd_locked("PING\n");
            snprintf(g_status, sizeof(g_status), "%s",
                     g_connected ? "Helper terhubung."
                                 : "Mencoba sambung ulang...");
            g_status_err = !g_connected;
        } else if (vk == VK_BACK)
            g_screen = SCR_MAIN;
        break;
    }
}

static void handle_char_locked(unsigned int ch)
{
    size_t len;
    if (g_screen != SCR_SEARCH || ch < 32 || ch == 127)
        return;
    len = strlen(g_query);
    if (ch < 128) {
        if (len + 1 < sizeof(g_query)) {
            g_query[len] = (char)ch;
            g_query[len + 1] = '\0';
        }
    } else {
        /* encode codepoint as UTF-8 */
        char enc[4];
        int n = 0;
        if (ch < 0x800) {
            enc[n++] = (char)(0xC0 | (ch >> 6));
            enc[n++] = (char)(0x80 | (ch & 0x3F));
        } else {
            enc[n++] = (char)(0xE0 | (ch >> 12));
            enc[n++] = (char)(0x80 | ((ch >> 6) & 0x3F));
            enc[n++] = (char)(0x80 | (ch & 0x3F));
        }
        if (len + (size_t)n < sizeof(g_query)) {
            memcpy(g_query + len, enc, n);
            g_query[len + n] = '\0';
        }
    }
}


/* ------------------------------------------------------- input blocking */
/* While the phone is open the game must not see keys/mouse: GTA IV
   polls DirectInput + GetAsyncKeyState, window messages alone are not
   enough (arrow-up opened Niko's own phone, Esc the pause menu).
   We IAT-hook the polling APIs in game modules and wrap the
   DirectInput keyboard/mouse devices, zeroing their state. */
typedef SHORT (WINAPI *GetAsyncKeyStateFn)(int);
typedef SHORT (WINAPI *GetKeyStateFn)(int);
typedef BOOL (WINAPI *GetKeyboardStateFn)(PBYTE);
typedef HRESULT (WINAPI *DirectInput8CreateFn)(HINSTANCE, DWORD, REFIID,
                                               LPVOID *, LPUNKNOWN);
static GetAsyncKeyStateFn g_orig_gaks;
static GetKeyStateFn g_orig_gks;
static GetKeyboardStateFn g_orig_gkbs;
static DirectInput8CreateFn g_orig_di8create;

static SHORT WINAPI hook_gaks(int vk)
{
    if (g_open)
        return 0;
    return g_orig_gaks(vk);
}
static SHORT WINAPI hook_gks(int vk)
{
    if (g_open)
        return 0;
    return g_orig_gks(vk);
}
static BOOL WINAPI hook_gkbs(PBYTE state)
{
    BOOL r = g_orig_gkbs(state);
    if (g_open && state)
        memset(state, 0, 256);
    return r;
}

typedef HRESULT (WINAPI *DICreateDeviceFn)(IDirectInput8 *, REFGUID,
                                           IDirectInputDevice8 **, LPUNKNOWN);
typedef HRESULT (WINAPI *DIGetDeviceStateFn)(IDirectInputDevice8 *, DWORD,
                                             LPVOID);
typedef HRESULT (WINAPI *DIGetDeviceDataFn)(IDirectInputDevice8 *, DWORD,
                                            LPDIDEVICEOBJECTDATA, LPDWORD,
                                            DWORD);
static DICreateDeviceFn g_orig_create_device;
static DIGetDeviceStateFn g_orig_get_state;
static DIGetDeviceDataFn g_orig_get_data;

static HRESULT WINAPI hook_get_state(IDirectInputDevice8 *dev, DWORD cb,
                                     LPVOID data)
{
    HRESULT hr = g_orig_get_state(dev, cb, data);
    if (g_open && SUCCEEDED(hr) && data &&
        (cb == 256 || cb == sizeof(DIMOUSESTATE) ||
         cb == sizeof(DIMOUSESTATE2)))
        memset(data, 0, cb);
    return hr;
}
static HRESULT WINAPI hook_get_data(IDirectInputDevice8 *dev, DWORD cb,
                                    LPDIDEVICEOBJECTDATA data,
                                    LPDWORD inout, DWORD flags)
{
    HRESULT hr = g_orig_get_data(dev, cb, data, inout, flags);
    if (g_open && inout)
        *inout = 0;
    return hr;
}
static void patch_vtable(void *obj, int idx, void *fn, void **orig_out)
{
    void **vt = *(void ***)obj;
    DWORD old;
    if (vt[idx] == fn)
        return;
    if (!*orig_out)
        *orig_out = vt[idx];
    if (VirtualProtect(&vt[idx], sizeof(void *), PAGE_READWRITE, &old)) {
        vt[idx] = fn;
        VirtualProtect(&vt[idx], sizeof(void *), old, &old);
    }
}
static HRESULT WINAPI hook_create_device(IDirectInput8 *di, REFGUID guid,
                                         IDirectInputDevice8 **dev,
                                         LPUNKNOWN outer)
{
    HRESULT hr = g_orig_create_device(di, guid, dev, outer);
    if (SUCCEEDED(hr) && dev && *dev) {
        patch_vtable(*dev, 9, (void *)hook_get_state,
                     (void **)&g_orig_get_state);
        patch_vtable(*dev, 10, (void *)hook_get_data,
                     (void **)&g_orig_get_data);
        LOG("DirectInput device wrapped (guid %08lx-%04x-%04x)",
            (unsigned long)guid->Data1, guid->Data2, guid->Data3);
    }
    return hr;
}
static HRESULT WINAPI __attribute__((unused)) hook_di8create(HINSTANCE inst, DWORD ver, REFIID riid,
                                     LPVOID *out, LPUNKNOWN outer)
{
    HRESULT hr = g_orig_di8create(inst, ver, riid, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        patch_vtable(*out, 3, (void *)hook_create_device,
                     (void **)&g_orig_create_device);
        LOG("DirectInput8 wrapped");
    }
    return hr;
}

/* Patch one module's IAT entries for the polling APIs. Returns count. */
static int patch_module_iat(HMODULE mod)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt;
    IMAGE_IMPORT_DESCRIPTOR *imp;
    int patched = 0;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;
    nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;
    {
        DWORD rva = nt->OptionalHeader
                        .DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT]
                        .VirtualAddress;
        if (!rva)
            return 0;
        imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + rva);
    }
    for (; imp->Name; imp++) {
        IMAGE_THUNK_DATA *thunk, *orig;
        if (!imp->FirstThunk)
            continue;
        thunk = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        orig = imp->OriginalFirstThunk
                   ? (IMAGE_THUNK_DATA *)(base + imp->OriginalFirstThunk)
                   : thunk;
        for (; orig->u1.AddressOfData; orig++, thunk++) {
            const char *name;
            void *replacement = NULL;
            void **orig_slot = NULL;
            DWORD old;
            if (orig->u1.Ordinal & IMAGE_ORDINAL_FLAG)
                continue;
            name = (const char *)(base + orig->u1.AddressOfData + 2);
            if (!strcmp(name, "GetAsyncKeyState")) {
                replacement = (void *)hook_gaks;
                orig_slot = (void **)&g_orig_gaks;
            } else if (!strcmp(name, "GetKeyState")) {
                replacement = (void *)hook_gks;
                orig_slot = (void **)&g_orig_gks;
            } else if (!strcmp(name, "GetKeyboardState")) {
                replacement = (void *)hook_gkbs;
                orig_slot = (void **)&g_orig_gkbs;
            } else {
                continue;
            }
            if ((void *)thunk->u1.Function == replacement)
                continue;
            if (!*orig_slot)
                *orig_slot = (void *)thunk->u1.Function;
            if (VirtualProtect(&thunk->u1.Function, sizeof(void *),
                               PAGE_READWRITE, &old)) {
                thunk->u1.Function = (ULONG_PTR)replacement;
                VirtualProtect(&thunk->u1.Function, sizeof(void *),
                               old, &old);
                patched++;
                LOG("input hook entry: %s", name);
            }
        }
    }
    return patched;
}

static void install_input_hooks(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,
                                           GetCurrentProcessId());
    int total = 0, modules = 0;
    if (snap == INVALID_HANDLE_VALUE) {
        LOG("input hooks: module snapshot failed err=%lu", GetLastError());
        return;
    }
    {
        MODULEENTRY32 me;
        me.dwSize = sizeof(me);
        if (Module32First(snap, &me)) {
            do {
                char lower[MAX_PATH];
                int i;
                if (me.hModule == (HMODULE)g_self)
                    continue;
                snprintf(lower, sizeof(lower), "%s", me.szExePath);
                for (i = 0; lower[i]; i++)
                    if (lower[i] >= 'A' && lower[i] <= 'Z')
                        lower[i] += 32;
                if (strstr(lower, "\\windows\\system32\\") ||
                    strstr(lower, "\\windows\\syswow64\\"))
                    continue;
                /* Only the game exe: patching the ASI loader proxy
                   (dinput8.dll) / steamclient / comctl32 caused a
                   startup crash in v0.2.0. */
                if (me.hModule != GetModuleHandleA(NULL))
                    continue;
                {
                    int n = patch_module_iat(me.hModule);
                    if (n > 0) {
                        modules++;
                        total += n;
                        LOG("input hooks: %d entries in %s", n, me.szModule);
                    }
                }
            } while (Module32Next(snap, &me));
        }
    }
    CloseHandle(snap);
    /* fallbacks if no IAT entry was found (delay-loaded etc.) */
    if (!g_orig_gaks)
        g_orig_gaks = (GetAsyncKeyStateFn)(void *)
            GetProcAddress(GetModuleHandleA("user32.dll"),
                           "GetAsyncKeyState");
    if (!g_orig_gks)
        g_orig_gks = (GetKeyStateFn)(void *)
            GetProcAddress(GetModuleHandleA("user32.dll"), "GetKeyState");
    if (!g_orig_gkbs)
        g_orig_gkbs = (GetKeyboardStateFn)(void *)
            GetProcAddress(GetModuleHandleA("user32.dll"),
                           "GetKeyboardState");
    LOG("input hooks installed: %d entries in %d modules", total, modules);
    (void)0; /* DirectInput vtable patching removed in v0.2.3:
                it crashed the game at startup (UAL proxy objects).
                Polling-API IAT hooks in GTAIV.exe only for now. */
}

static LRESULT CALLBACK hook_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_KEYDOWN && (int)wp == g_toggle_vk && !(lp & 0x40000000)) {
        EnterCriticalSection(&g_lock);
        g_open = !g_open;
        LOG("phone %s", g_open ? "opened" : "closed");
        LeaveCriticalSection(&g_lock);
        return 0;
    }
    if (g_open) {
        switch (msg) {
        case WM_KEYDOWN:
            EnterCriticalSection(&g_lock);
            handle_key_locked((int)wp);
            LeaveCriticalSection(&g_lock);
            return 0;
        case WM_CHAR:
            EnterCriticalSection(&g_lock);
            handle_char_locked((unsigned int)wp);
            LeaveCriticalSection(&g_lock);
            return 0;
        case WM_KEYUP:
        case WM_SYSCHAR:
            return 0;
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
            if (wp == VK_TAB || wp == VK_F4)
                break; /* let Alt+Tab / Alt+F4 through */
            return 0;
        case WM_INPUT:
            return DefWindowProcA(hwnd, msg, wp, lp);
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            return 0;
        default:
            break;
        }
    }
    return CallWindowProcA(g_orig_wndproc, hwnd, msg, wp, lp);
}

static BOOL CALLBACK find_window_cb(HWND hwnd, LPARAM lp)
{
    DWORD pid = 0;
    RECT rc;
    long area;
    char cls[128];
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd))
        return TRUE;
    GetClassNameA(hwnd, cls, sizeof(cls));
    if (!strcmp(cls, "YTMusicRadioDummy"))
        return TRUE;
    if (!GetClientRect(hwnd, &rc))
        return TRUE;
    area = (rc.right - rc.left) * (rc.bottom - rc.top);
    if (area > *(long *)lp) {
        *(long *)lp = area;
        g_game_hwnd = hwnd;
    }
    return TRUE;
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    void *addr = ep->ExceptionRecord->ExceptionAddress;
    HMODULE mod = NULL;
    char modpath[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)addr, &mod);
    if (mod)
        GetModuleFileNameA(mod, modpath, sizeof(modpath));
    LOG("CRASH exception 0x%08lx at %p module=%s offset=0x%lx",
        (unsigned long)ep->ExceptionRecord->ExceptionCode, addr, modpath,
        mod ? (unsigned long)((char *)addr - (char *)mod) : 0UL);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI veh_filter(EXCEPTION_POINTERS *ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == 0xC0000005 || code == 0xC00000FD || code == 0xC0000374 ||
        code == 0xC0000409 || code == 0xC000001D || code == 0xC0000094)
        return crash_filter(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD WINAPI init_thread(LPVOID unused)
{
    int i;
    (void)unused;
    Sleep(500);
    SetUnhandledExceptionFilter(crash_filter);
    AddVectoredExceptionHandler(1, veh_filter);
    find_data_dir();
    load_config();
    LOG("YTMusicRadio v0.2.3 test build init, asi_dir=%s data_dir=%s",
        g_asi_dir, g_data_dir);
    CreateThread(NULL, 0, sender_thread, NULL, 0, NULL);
    CreateThread(NULL, 0, pipe_thread, NULL, 0, NULL);
    install_input_hooks();
    if (!install_d3d_hook())
        LOG("D3D9 hook FAILED - phone UI will not draw");
    for (i = 0; i < 120 && !g_subclassed; i++) {
        long area = 0;
        g_game_hwnd = NULL;
        EnumWindows(find_window_cb, (LPARAM)&area);
        if (g_game_hwnd && area > 100000) {
            char cls[128], title[256];
            GetClassNameA(g_game_hwnd, cls, sizeof(cls));
            GetWindowTextA(g_game_hwnd, title, sizeof(title));
            g_orig_wndproc = (WNDPROC)(LONG_PTR)
                SetWindowLongPtrA(g_game_hwnd, GWLP_WNDPROC,
                                  (LONG_PTR)hook_wndproc);
            if (g_orig_wndproc) {
                g_subclassed = 1;
                LOG("window subclassed hwnd=%p class=%s title=%s",
                    (void *)g_game_hwnd, cls, title);
            } else {
                LOG("SetWindowLongPtr failed err=%lu", GetLastError());
            }
        }
        if (!g_subclassed)
            Sleep(500);
    }
    if (!g_subclassed)
        LOG("game window not found; toggle-key polling fallback only");
    install_input_hooks(); /* catch modules loaded after init */
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    char path[MAX_PATH], *slash;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_lock);
        InitializeCriticalSection(&g_send_lock);
        InitializeCriticalSection(&g_sendq_lock);
        g_send_event = CreateEventA(NULL, FALSE, FALSE, NULL);
        GetModuleFileNameA(inst, path, sizeof(path));
        slash = strrchr(path, '\\');
        if (slash) *slash = '\0';
        snprintf(g_asi_dir, sizeof(g_asi_dir), "%s", path);
        CreateThread(NULL, 0, init_thread, NULL, 0, NULL);
    }
    return TRUE;
}
