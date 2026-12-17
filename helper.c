/*
 * ytm-helper.exe - 64-bit helper for the GTA IV YouTube Music radio mod.
 * Test build v0.2.3.
 *
 * GTA IV is 32-bit, innertube.dll is x86-64, so this helper runs as a
 * separate process: it loads innertube.dll at runtime, talks to the ASI
 * over \\.\pipe\YTMusicRadioPipe-v1 (UTF-8, tab-separated lines), and
 * plays audio natively: Media Foundation IMFSourceReader decodes the
 * AAC stream, WASAPI shared mode renders it. No external player.
 *
 * Files next to the exe: innertube.dll, config.ini, ytm-helper.log.
 */
#define _WIN32_WINNT 0x0601
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
/* MF headers before audioclient.h: ksmedia.h (pulled in by the latter)
 * conflicts with strmif.h (pulled in by mfapi.h) in MinGW otherwise. */
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <ctype.h>

#define PIPE_NAME "\\\\.\\pipe\\YTMusicRadioPipe-v1"
#define MAX_LINE 8192
#define MAX_ITEMS 100
#define MAX_LYRIC_LINES 500
#define IDLE_EXIT_MS 5000
#define IT_OUT_CAP (1024u * 1024u)

/* WASAPI GUIDs: not in MinGW's libuuid, and guiddef.h is already in
 * extern mode by the time audioclient.h is included. */
static const GUID kCLSID_MMDeviceEnumerator =
    { 0xbcde0395, 0xe52f, 0x467c,
      { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const GUID kIID_IMMDeviceEnumerator =
    { 0xa95664d2, 0x9614, 0x4f35,
      { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const GUID kIID_IAudioClient =
    { 0x1cb9ad4c, 0xdbfa, 0x4c32,
      { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const GUID kIID_IAudioRenderClient =
    { 0xf294acfc, 0x3146, 0x4483,
      { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */
static char g_exe_dir[MAX_PATH];
static FILE *g_log_file = NULL;
static CRITICAL_SECTION g_log_cs;
static CRITICAL_SECTION g_pipe_cs;   /* guards pipe handle + writes   */
static CRITICAL_SECTION g_seq_cs;    /* keeps LIST/LYRICS/ENDED atomic */
static CRITICAL_SECTION g_it_cs;     /* serializes it_call (not TS)    */
static CRITICAL_SECTION g_pb_cs;     /* playback state                 */
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static volatile LONG g_client_connected = 0;
static volatile LONG g_volume_pct = 80;
static char g_cookie_file[MAX_PATH]; /* empty = pass NULL */

typedef int64_t (*it_call_fn)(const char *, const char *, const char *,
                              const char *, char *, uint64_t);
static it_call_fn g_it_call = NULL;

/* Playback state (all fields under g_pb_cs unless noted). */
static LONG g_generation = 0;        /* bumped by PLAY and STOP        */
static int g_paused = 0;
static int g_loaded = 0;             /* reader+WASAPI ready            */
static LONG g_loaded_gen = -1;
static int g_busy = 0;               /* manager inside a track         */
static LONG g_busy_gen = -1;
static int g_has_pending = 0;
static char g_pend_id[128], g_pend_title[512], g_pend_artist[512];
static char g_cur_id[128], g_cur_title[512], g_cur_artist[512];
static long long g_dur_ms = 0;
static long long g_pos_ms = 0;       /* cached by the render loop      */
static IAudioClient *g_client = NULL;      /* shared, AddRef'd        */
static int g_client_started = 0;
static IMFSourceReader *g_reader = NULL;   /* shared, AddRef'd        */
static HANDLE g_pending_event = NULL;

/* ------------------------------------------------------------------ */
/* Logging                                                             */
/* ------------------------------------------------------------------ */
static void log_msg(const char *fmt, ...)
{
    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    EnterCriticalSection(&g_log_cs);
    if (g_log_file) {
        fprintf(g_log_file, "[%04d-%02d-%02d %02d:%02d:%02d.%03d] %s\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                st.wSecond, st.wMilliseconds, body);
        fflush(g_log_file);
    }
    fprintf(stderr, "[ytm-helper] %s\n", body);
    fflush(stderr);
    LeaveCriticalSection(&g_log_cs);
}

static void log_hr(const char *stage, HRESULT hr)
{
    log_msg("%s: HRESULT 0x%08lX%s", stage, (unsigned long)hr,
            SUCCEEDED(hr) ? " (ok)" : " (FAILED)");
}

/* ------------------------------------------------------------------ */
/* Small string helpers                                                */
/* ------------------------------------------------------------------ */
/* Copy src to dst, replacing tab/CR/LF with spaces, truncating to cap
 * bytes without splitting a UTF-8 sequence at the cut. */
static void sanitize_copy(char *dst, size_t cap, const char *src)
{
    if (cap == 0) return;
    if (!src) src = "";
    size_t n = strlen(src);
    int truncated = 0;
    if (n >= cap) { n = cap - 1; truncated = 1; }
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        dst[i] = (c == '\t' || c == '\r' || c == '\n') ? ' ' : c;
    }
    if (truncated) {
        while (n > 0 && ((unsigned char)dst[n - 1] & 0xC0) == 0x80) n--;
        if (n > 0 && (unsigned char)dst[n - 1] >= 0xC0) n--;
    }
    dst[n] = '\0';
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    sanitize_copy(dst, cap, src);
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

/* Split line in place on tabs, preserving empty fields. */
static int split_tabs(char *line, char **fields, int max_fields)
{
    int n = 0;
    char *p = line;
    while (n < max_fields) {
        fields[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
    }
    return n;
}

static void join_path(char *dst, size_t cap, const char *dir,
                      const char *name)
{
    snprintf(dst, cap, "%s\\%s", dir, name);
}

/* ------------------------------------------------------------------ */
/* Pipe sending (whole lines, atomic under g_pipe_cs)                  */
/* ------------------------------------------------------------------ */
static int send_line_raw(const char *line)
{
    char buf[MAX_LINE + 1024];
    int len = snprintf(buf, sizeof(buf), "%s\n", line);
    if (len < 0) return 0;
    if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;

    EnterCriticalSection(&g_pipe_cs);
    if (!g_client_connected || g_pipe == INVALID_HANDLE_VALUE) {
        LeaveCriticalSection(&g_pipe_cs);
        return 0;
    }
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    int ok = 1;
    int off = 0;
    while (off < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD written = 0;
        BOOL r = WriteFile(g_pipe, buf + off, (DWORD)(len - off),
                           &written, &ov);
        if (!r) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                if (!GetOverlappedResult(g_pipe, &ov, &written, TRUE)) {
                    log_msg("pipe write failed: GetLastError=%lu",
                            (unsigned long)GetLastError());
                    ok = 0;
                    break;
                }
            } else {
                log_msg("pipe write failed: GetLastError=%lu",
                        (unsigned long)err);
                ok = 0;
                break;
            }
        }
        if (written == 0) { ok = 0; break; }
        off += (int)written;
    }
    if (ev) CloseHandle(ev);
    LeaveCriticalSection(&g_pipe_cs);
    return ok;
}

static int sendf_raw(const char *fmt, ...)
{
    char line[MAX_LINE + 512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    return send_line_raw(line);
}

/* Single-line send that cannot interleave into a LIST/LYRICS block. */
static int sendf(const char *fmt, ...)
{
    char line[MAX_LINE + 512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    EnterCriticalSection(&g_seq_cs);
    int ok = send_line_raw(line);
    LeaveCriticalSection(&g_seq_cs);
    return ok;
}

static void send_err(const char *msg)
{
    char clean[320];
    sanitize_copy(clean, sizeof(clean), msg && msg[0] ? msg : "error");
    log_msg("sending ERR: %s", clean);
    sendf("ERR\t%s", clean);
}

/* STATE with explicit snapshot values. Caller must NOT hold g_seq_cs. */
static void send_state(int playing, long long pos, long long dur,
                       const char *id, const char *title,
                       const char *artist)
{
    char cid[128], ct[512], ca[512];
    sanitize_copy(cid, sizeof(cid), id);
    sanitize_copy(ct, sizeof(ct), title);
    sanitize_copy(ca, sizeof(ca), artist);
    if (pos < 0) pos = 0;
    if (dur < 0) dur = 0;
    sendf("STATE\t%d\t%lld\t%lld\t%s\t%s\t%s",
          playing ? 1 : 0, pos, dur, cid, ct, ca);
}

/* Snapshot current/pending metadata and send STATE. playing_override:
 * -1 = derive from paused/loaded, else forced 0/1. */
static void send_state_snapshot(int playing_override, int zero_pos)
{
    char id[128], title[512], artist[512];
    long long pos, dur;
    int playing;
    EnterCriticalSection(&g_pb_cs);
    if (g_has_pending) {
        copy_str(id, sizeof(id), g_pend_id);
        copy_str(title, sizeof(title), g_pend_title);
        copy_str(artist, sizeof(artist), g_pend_artist);
        pos = 0; dur = 0;
    } else {
        copy_str(id, sizeof(id), g_cur_id);
        copy_str(title, sizeof(title), g_cur_title);
        copy_str(artist, sizeof(artist), g_cur_artist);
        pos = zero_pos ? 0 : g_pos_ms;
        dur = g_dur_ms;
    }
    playing = (g_loaded && g_loaded_gen == g_generation && !g_paused);
    LeaveCriticalSection(&g_pb_cs);
    if (playing_override >= 0) playing = playing_override;
    send_state(playing, pos, dur, id, title, artist);
}

/* ------------------------------------------------------------------ */
/* innertube.dll                                                       */
/* ------------------------------------------------------------------ */
/* Returns it_call's return value; out is always NUL-terminated. */
static int64_t call_it(const char *mode, const char *arg1,
                       const char *arg2, char *out, uint64_t cap)
{
    if (cap > 0) out[0] = '\0';
    if (!g_it_call) {
        snprintf(out, (size_t)cap, "innertube.dll is not loaded");
        log_msg("it_call mode=%s skipped: dll not loaded", mode);
        return -100;
    }
    EnterCriticalSection(&g_it_cs);
    ULONGLONG t0 = GetTickCount64();
    int64_t ret = g_it_call(mode, arg1, arg2,
                            g_cookie_file[0] ? g_cookie_file : NULL,
                            out, cap);
    ULONGLONG dt = GetTickCount64() - t0;
    LeaveCriticalSection(&g_it_cs);
    if (cap > 0) out[cap - 1] = '\0';
    log_msg("it_call mode=%s ret=%lld bytes=%lld took=%llums",
            mode, (long long)ret,
            (long long)(ret > 0 ? ret : (int64_t)strlen(out)),
            (unsigned long long)dt);
    return ret;
}

/* ERR from a failed it_call: first line of output, max 200 chars. */
static void send_it_err(int64_t ret, const char *out, const char *what)
{
    char first[512];
    const char *nl = strchr(out, '\n');
    size_t n = nl ? (size_t)(nl - out) : strlen(out);
    if (n >= sizeof(first)) n = sizeof(first) - 1;
    memcpy(first, out, n);
    first[n] = '\0';
    char *t = trim(first);
    if (!t[0]) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s failed (code %lld)",
                 what, (long long)ret);
        send_err(msg);
    } else {
        char clean[201];
        sanitize_copy(clean, sizeof(clean), t);
        send_err(clean);
    }
}

/* ------------------------------------------------------------------ */
/* LIST / LYRICS commands                                              */
/* ------------------------------------------------------------------ */
static void do_list(const char *kind, const char *echo, const char *mode,
                    const char *arg1, const char *arg2, int video_only)
{
    char *out = (char *)malloc(IT_OUT_CAP);
    if (!out) { send_err("out of memory"); return; }
    int64_t ret = call_it(mode, arg1, arg2, out, IT_OUT_CAP);
    if (ret < 0) {
        send_it_err(ret, out, kind);
        free(out);
        return;
    }
    char clean_echo[512];
    sanitize_copy(clean_echo, sizeof(clean_echo), echo ? echo : "");

    int count = 0;
    EnterCriticalSection(&g_seq_cs);
    if (!sendf_raw("LIST_BEGIN\t%s\t%s", kind, clean_echo)) {
        LeaveCriticalSection(&g_seq_cs);
        log_msg("list kind=%s aborted: client gone", kind);
        free(out);
        return;
    }
    char *p = out;
    while (*p && count < MAX_ITEMS) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *line = p;
        p = nl ? nl + 1 : p + strlen(p);
        size_t ll = strlen(line);
        while (ll > 0 && line[ll - 1] == '\r') line[--ll] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;
        char *fields[3];
        int nf = split_tabs(line, fields, 3);
        const char *id = fields[0];
        const char *title = nf > 1 ? fields[1] : "";
        const char *subtitle = nf > 2 ? fields[2] : "";
        if (video_only) {
            if (strlen(id) != 11) continue;
        } else {
            if (id[0] == '\0') continue;
        }
        char cid[256], ct[512], cs[512];
        sanitize_copy(cid, sizeof(cid), id);
        sanitize_copy(ct, sizeof(ct), title);
        sanitize_copy(cs, sizeof(cs), subtitle);
        if (!sendf_raw("ITEM\t%s\t%s\t%s", cid, ct, cs))
            break;
        count++;
    }
    sendf_raw("LIST_END\t%d", count);
    LeaveCriticalSection(&g_seq_cs);
    log_msg("list kind=%s sent %d items", kind, count);
    free(out);
}

static void do_lyrics(const char *video_id)
{
    char *out = (char *)malloc(IT_OUT_CAP);
    if (!out) { send_err("out of memory"); return; }
    int64_t ret = call_it("lyrics", video_id, NULL, out, IT_OUT_CAP);
    if (ret < 0) {
        send_it_err(ret, out, "lyrics");
        free(out);
        return;
    }
    char cid[128];
    sanitize_copy(cid, sizeof(cid), video_id);
    int count = 0;
    EnterCriticalSection(&g_seq_cs);
    sendf_raw("LYRICS_BEGIN\t%s", cid);
    char *p = out;
    /* A trailing newline ends the last line; it is not an extra line. */
    while (*p && count < MAX_LYRIC_LINES) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *line = p;
        p = nl ? nl + 1 : p + strlen(p);
        size_t ll = strlen(line);
        while (ll > 0 && line[ll - 1] == '\r') line[--ll] = '\0';
        char clean[501];
        sanitize_copy(clean, sizeof(clean), line);
        sendf_raw("LINE\t%s", clean);
        count++;
    }
    sendf_raw("LYRICS_END\t%d", count);
    LeaveCriticalSection(&g_seq_cs);
    log_msg("lyrics videoId=%s sent %d lines", cid, count);
    free(out);
}

/* ------------------------------------------------------------------ */
/* Playback: Media Foundation decode -> WASAPI shared render           */
/* ------------------------------------------------------------------ */
static int gen_current(LONG gen)
{
    EnterCriticalSection(&g_pb_cs);
    int ok = (gen == g_generation);
    LeaveCriticalSection(&g_pb_cs);
    return ok;
}

/* Flush the shared reader (if any) to try to unblock ReadSample. */
static void flush_reader(void)
{
    IMFSourceReader *reader = NULL;
    EnterCriticalSection(&g_pb_cs);
    if (g_reader) {
        reader = g_reader;
        reader->lpVtbl->AddRef(reader);
    }
    LeaveCriticalSection(&g_pb_cs);
    if (reader) {
        HRESULT hr = reader->lpVtbl->Flush(
            reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM);
        log_hr("IMFSourceReader::Flush (stop/switch)", hr);
        reader->lpVtbl->Release(reader);
    }
}

typedef struct {
    IMMDevice *device;
    IAudioClient *client;
    IAudioRenderClient *render;
    WAVEFORMATEX *mix;          /* CoTaskMemAlloc'd by GetMixFormat */
    UINT32 buffer_frames;
    int sample_rate;
    int dest_channels;
    int dest_is_float;          /* 1 = float32, 0 = int16 */
} Wasapi;

static void wasapi_release(Wasapi *w)
{
    if (w->render) w->render->lpVtbl->Release(w->render);
    if (w->client) w->client->lpVtbl->Release(w->client);
    if (w->device) w->device->lpVtbl->Release(w->device);
    if (w->mix) CoTaskMemFree(w->mix);
    memset(w, 0, sizeof(*w));
}

/* 1 = float32, 0 = int16, -1 = unsupported. */
static int mix_format_kind(const WAVEFORMATEX *fmt)
{
    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT &&
        fmt->wBitsPerSample == 32)
        return 1;
    if (fmt->wFormatTag == WAVE_FORMAT_PCM && fmt->wBitsPerSample == 16)
        return 0;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        fmt->cbSize >= (WORD)(sizeof(WAVEFORMATEXTENSIBLE) -
                              sizeof(WAVEFORMATEX))) {
        const WAVEFORMATEXTENSIBLE *ext =
            (const WAVEFORMATEXTENSIBLE *)fmt;
        const GUID *sub = &ext->SubFormat;
        /* KSDATAFORMAT_SUBTYPE_IEEE_FLOAT / _PCM share the tail. */
        if (sub->Data2 == 0x0000 && sub->Data3 == 0x0010 &&
            sub->Data4[0] == 0x80 && sub->Data4[1] == 0x00 &&
            sub->Data4[2] == 0x00 && sub->Data4[3] == 0xaa &&
            sub->Data4[4] == 0x00 && sub->Data4[5] == 0x38 &&
            sub->Data4[6] == 0x9b && sub->Data4[7] == 0x71) {
            if (sub->Data1 == WAVE_FORMAT_IEEE_FLOAT &&
                fmt->wBitsPerSample == 32)
                return 1;
            if (sub->Data1 == WAVE_FORMAT_PCM &&
                fmt->wBitsPerSample == 16)
                return 0;
        }
    }
    return -1;
}

/* Open default render endpoint and fetch its mix format. */
static HRESULT wasapi_open_device(Wasapi *w)
{
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&kCLSID_MMDeviceEnumerator, NULL,
                                  CLSCTX_ALL, &kIID_IMMDeviceEnumerator,
                                  (void **)&en);
    log_hr("CoCreateInstance(MMDeviceEnumerator)", hr);
    if (FAILED(hr)) return hr;

    hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole,
                                             &w->device);
    log_hr("IMMDeviceEnumerator::GetDefaultAudioEndpoint", hr);
    en->lpVtbl->Release(en);
    if (FAILED(hr)) return hr;

    IAudioClient *tmp = NULL;
    hr = w->device->lpVtbl->Activate(w->device, &kIID_IAudioClient,
                                     CLSCTX_ALL, NULL, (void **)&tmp);
    log_hr("IMMDevice::Activate(IAudioClient) for mix format", hr);
    if (FAILED(hr)) return hr;
    hr = tmp->lpVtbl->GetMixFormat(tmp, &w->mix);
    log_hr("IAudioClient::GetMixFormat", hr);
    tmp->lpVtbl->Release(tmp);
    if (FAILED(hr)) return hr;

    log_msg("WASAPI mix format: tag=0x%04X channels=%u rate=%lu bits=%u "
            "blockAlign=%u cbSize=%u",
            w->mix->wFormatTag, w->mix->nChannels,
            (unsigned long)w->mix->nSamplesPerSec, w->mix->wBitsPerSample,
            w->mix->nBlockAlign, w->mix->cbSize);
    int kind = mix_format_kind(w->mix);
    if (kind < 0) {
        log_msg("WASAPI mix format unsupported (need float32 or int16)");
        return E_FAIL;
    }
    w->dest_is_float = kind;
    w->dest_channels = w->mix->nChannels;
    return S_OK;
}

/* Initialize a fresh IAudioClient at the given rate (mix format with
 * only the rate changed when it differs from the mix rate). */
static HRESULT wasapi_init_client(Wasapi *w, int rate)
{
    HRESULT hr = w->device->lpVtbl->Activate(
        w->device, &kIID_IAudioClient, CLSCTX_ALL, NULL,
        (void **)&w->client);
    log_hr("IMMDevice::Activate(IAudioClient)", hr);
    if (FAILED(hr)) return hr;

    WAVEFORMATEX *fmt = w->mix;
    WAVEFORMATEX *copy = NULL;
    if (rate != (int)w->mix->nSamplesPerSec) {
        size_t sz = sizeof(WAVEFORMATEX) + w->mix->cbSize;
        copy = (WAVEFORMATEX *)malloc(sz);
        if (!copy) return E_OUTOFMEMORY;
        memcpy(copy, w->mix, sz);
        copy->nSamplesPerSec = (DWORD)rate;
        copy->nAvgBytesPerSec = (DWORD)rate * copy->nBlockAlign;
        fmt = copy;
    }
    /* 1 second shared-mode buffer, default periodicity. */
    hr = w->client->lpVtbl->Initialize(w->client, AUDCLNT_SHAREMODE_SHARED,
                                       0, 10000000, 0, fmt, NULL);
    log_msg("IAudioClient::Initialize rate=%d: HRESULT 0x%08lX%s",
            rate, (unsigned long)hr, SUCCEEDED(hr) ? " (ok)" : " (FAILED)");
    free(copy);
    if (FAILED(hr)) return hr;

    hr = w->client->lpVtbl->GetBufferSize(w->client, &w->buffer_frames);
    log_hr("IAudioClient::GetBufferSize", hr);
    if (FAILED(hr)) return hr;
    log_msg("WASAPI buffer frames=%lu (%.0f ms at %d Hz)",
            (unsigned long)w->buffer_frames,
            rate > 0 ? 1000.0 * w->buffer_frames / rate : 0.0, rate);

    hr = w->client->lpVtbl->GetService(w->client,
                                       &kIID_IAudioRenderClient,
                                       (void **)&w->render);
    log_hr("IAudioClient::GetService(IAudioRenderClient)", hr);
    if (FAILED(hr)) return hr;
    w->sample_rate = rate;
    return S_OK;
}

static HRESULT mf_set_output_type(IMFSourceReader *reader, int rate)
{
    IMFMediaType *type = NULL;
    HRESULT hr = MFCreateMediaType(&type);
    log_hr("MFCreateMediaType", hr);
    if (FAILED(hr)) return hr;
    struct { const GUID *key; const GUID *val; } guids[2] = {
        { &MF_MT_MAJOR_TYPE, &MFMediaType_Audio },
        { &MF_MT_SUBTYPE, &MFAudioFormat_Float },
    };
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        hr = type->lpVtbl->SetGUID(type, guids[i].key, guids[i].val);
        log_msg("IMFMediaType::SetGUID[%d] rate=%d: HRESULT 0x%08lX",
                i, rate, (unsigned long)hr);
    }
    struct { const GUID *key; UINT32 val; } ints[5] = {
        { &MF_MT_AUDIO_NUM_CHANNELS, 2 },
        { &MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate },
        { &MF_MT_AUDIO_BITS_PER_SAMPLE, 32 },
        { &MF_MT_AUDIO_BLOCK_ALIGNMENT, 8 },
        { &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)rate * 8u },
    };
    for (int i = 0; i < 5 && SUCCEEDED(hr); i++) {
        hr = type->lpVtbl->SetUINT32(type, ints[i].key, ints[i].val);
        log_msg("IMFMediaType::SetUINT32[%d]=%lu rate=%d: HRESULT 0x%08lX",
                i, (unsigned long)ints[i].val, rate, (unsigned long)hr);
    }
    if (SUCCEEDED(hr)) {
        hr = type->lpVtbl->SetUINT32(type, &MF_MT_ALL_SAMPLES_INDEPENDENT,
                                     TRUE);
        log_msg("IMFMediaType::SetUINT32(ALL_SAMPLES_INDEPENDENT): "
                "HRESULT 0x%08lX", (unsigned long)hr);
    }
    if (SUCCEEDED(hr)) {
        hr = reader->lpVtbl->SetCurrentMediaType(
            reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, type);
        log_msg("IMFSourceReader::SetCurrentMediaType float32/2ch/%dHz: "
                "HRESULT 0x%08lX%s", rate, (unsigned long)hr,
                SUCCEEDED(hr) ? " (ok)" : " (FAILED)");
    }
    type->lpVtbl->Release(type);
    return hr;
}

/* Start the shared client if this generation is current and not paused.
 * Returns 1 if the client is started afterwards. */
static int ensure_client_started(LONG gen, IAudioClient *client)
{
    int started = 0;
    EnterCriticalSection(&g_pb_cs);
    if (gen == g_generation && !g_paused && g_client == client) {
        if (!g_client_started) {
            HRESULT hr = client->lpVtbl->Start(client);
            log_hr("IAudioClient::Start", hr);
            if (SUCCEEDED(hr)) g_client_started = 1;
        }
        started = g_client_started;
    }
    LeaveCriticalSection(&g_pb_cs);
    return started;
}

enum play_outcome { OUT_SILENT, OUT_ENDED, OUT_ERROR };

static void play_track(LONG gen, const char *id, const char *title,
                       const char *artist)
{
    char err_msg[320] = "";
    enum play_outcome outcome = OUT_SILENT;
    char *out = NULL;
    char *url = NULL;
    WCHAR *wurl = NULL;
    IMFSourceReader *reader = NULL;
    Wasapi w;
    memset(&w, 0, sizeof(w));
    long long dur_ms = 0;
    long long final_pos_ms = 0;
    HRESULT hr;

    log_msg("playback loading gen=%ld videoId=%s title=%.80s",
            gen, id, title);

    /* 1. Resolve the AAC stream URL via innertube. */
    out = (char *)malloc(65536);
    if (!out) {
        snprintf(err_msg, sizeof(err_msg), "out of memory");
        outcome = OUT_ERROR;
        goto done;
    }
    int64_t ret = call_it("player-aac", id, NULL, out, 65536);
    if (!gen_current(gen)) goto done;           /* replaced: stay silent */
    if (ret < 0) {
        /* Reuse the list-style ERR text, but still send STATE 0. */
        char first[256];
        const char *nl = strchr(out, '\n');
        size_t n = nl ? (size_t)(nl - out) : strlen(out);
        if (n >= sizeof(first)) n = sizeof(first) - 1;
        memcpy(first, out, n);
        first[n] = '\0';
        char *t = trim(first);
        if (t[0]) sanitize_copy(err_msg, sizeof(err_msg), t);
        else snprintf(err_msg, sizeof(err_msg),
                      "player-aac failed (code %lld)", (long long)ret);
        outcome = OUT_ERROR;
        goto done;
    }
    {
        char *p = out;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            char *line = p;
            p = nl ? nl + 1 : p + strlen(p);
            size_t ll = strlen(line);
            while (ll > 0 && line[ll - 1] == '\r') line[--ll] = '\0';
            if (strncmp(line, "url=", 4) == 0 && line[4]) {
                free(url);
                url = _strdup(line + 4);
            } else if (strncmp(line, "duration_ms=", 12) == 0) {
                dur_ms = strtoll(line + 12, NULL, 10);
            } else if (line[0]) {
                log_msg("player-aac field: %.120s", line);
            }
        }
    }
    free(out);
    out = NULL;
    if (!url) {
        snprintf(err_msg, sizeof(err_msg),
                 "player-aac returned no url");
        outcome = OUT_ERROR;
        goto done;
    }
    log_msg("player-aac url length=%u duration_ms=%lld",
            (unsigned)strlen(url), dur_ms);
    EnterCriticalSection(&g_pb_cs);
    if (gen == g_generation) g_dur_ms = dur_ms;
    LeaveCriticalSection(&g_pb_cs);

    /* 2. WASAPI endpoint + mix format (decides the sample rate). */
    hr = wasapi_open_device(&w);
    if (FAILED(hr)) {
        snprintf(err_msg, sizeof(err_msg),
                 "WASAPI endpoint failed (0x%08lX)", (unsigned long)hr);
        outcome = OUT_ERROR;
        goto done;
    }
    if (!gen_current(gen)) goto done;

    /* 3. Media Foundation source reader over the stream URL. */
    {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, url, -1, NULL, 0);
        if (wlen <= 0) {
            snprintf(err_msg, sizeof(err_msg), "URL conversion failed");
            outcome = OUT_ERROR;
            goto done;
        }
        wurl = (WCHAR *)malloc((size_t)wlen * sizeof(WCHAR));
        if (!wurl ||
            MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, wlen) <= 0) {
            snprintf(err_msg, sizeof(err_msg), "URL conversion failed");
            outcome = OUT_ERROR;
            goto done;
        }
    }
    hr = MFCreateSourceReaderFromURL(wurl, NULL, &reader);
    log_hr("MFCreateSourceReaderFromURL", hr);
    if (FAILED(hr)) {
        snprintf(err_msg, sizeof(err_msg),
                 "MFCreateSourceReaderFromURL failed (0x%08lX)",
                 (unsigned long)hr);
        outcome = OUT_ERROR;
        goto done;
    }
    /* Publish (borrowed pointer; cleared under g_pb_cs before Release)
     * so STOP/PLAY can Flush it from the command thread. */
    EnterCriticalSection(&g_pb_cs);
    g_reader = reader;
    LeaveCriticalSection(&g_pb_cs);

    hr = reader->lpVtbl->SetStreamSelection(
        reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    log_hr("IMFSourceReader::SetStreamSelection(ALL,FALSE)", hr);
    hr = reader->lpVtbl->SetStreamSelection(
        reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    log_hr("IMFSourceReader::SetStreamSelection(FIRST_AUDIO,TRUE)", hr);
    if (FAILED(hr)) {
        snprintf(err_msg, sizeof(err_msg),
                 "no audio stream (0x%08lX)", (unsigned long)hr);
        outcome = OUT_ERROR;
        goto done;
    }

    if (dur_ms <= 0) {
        PROPVARIANT prop;
        PropVariantInit(&prop);
        hr = reader->lpVtbl->GetPresentationAttribute(
            reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION,
            &prop);
        log_hr("IMFSourceReader::GetPresentationAttribute(MF_PD_DURATION)",
               hr);
        if (SUCCEEDED(hr) && prop.vt == VT_UI8) {
            dur_ms = (long long)(prop.uhVal.QuadPart / 10000ULL);
            log_msg("MF_PD_DURATION -> duration_ms=%lld", dur_ms);
            EnterCriticalSection(&g_pb_cs);
            if (gen == g_generation) g_dur_ms = dur_ms;
            LeaveCriticalSection(&g_pb_cs);
        }
        PropVariantClear(&prop);
    }

    /* 4. Output type + WASAPI init, trying mix rate, then 48000/44100. */
    {
        int rates[3] = { (int)w.mix->nSamplesPerSec, 48000, 44100 };
        HRESULT last_hr = E_FAIL;
        int ok = 0;
        for (int i = 0; i < 3 && !ok; i++) {
            if (i > 0 && (rates[i] == rates[0] ||
                          (i == 2 && rates[i] == rates[1])))
                continue;
            if (!gen_current(gen)) goto done;
            hr = mf_set_output_type(reader, rates[i]);
            last_hr = hr;
            if (FAILED(hr)) continue;
            hr = wasapi_init_client(&w, rates[i]);
            last_hr = hr;
            if (FAILED(hr)) {
                if (w.render) {
                    w.render->lpVtbl->Release(w.render);
                    w.render = NULL;
                }
                if (w.client) {
                    w.client->lpVtbl->Release(w.client);
                    w.client = NULL;
                }
                continue;
            }
            ok = 1;
        }
        if (!ok) {
            snprintf(err_msg, sizeof(err_msg),
                     "audio format setup failed (0x%08lX)",
                     (unsigned long)last_hr);
            outcome = OUT_ERROR;
            goto done;
        }
    }

    /* Actual decoded format (expect float32, 2ch, w.sample_rate). */
    int src_channels = 2;
    {
        IMFMediaType *cur = NULL;
        hr = reader->lpVtbl->GetCurrentMediaType(
            reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur);
        log_hr("IMFSourceReader::GetCurrentMediaType", hr);
        if (SUCCEEDED(hr) && cur) {
            UINT32 ch = 0, rate = 0;
            HRESULT h1 = cur->lpVtbl->GetUINT32(
                cur, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            HRESULT h2 = cur->lpVtbl->GetUINT32(
                cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
            log_msg("decoded format: channels=%lu (hr 0x%08lX) "
                    "rate=%lu (hr 0x%08lX), render rate=%d",
                    (unsigned long)ch, (unsigned long)h1,
                    (unsigned long)rate, (unsigned long)h2, w.sample_rate);
            if (SUCCEEDED(h1) && ch >= 1 && ch <= 8)
                src_channels = (int)ch;
            GUID subtype;
            HRESULT h3 = cur->lpVtbl->GetGUID(cur, &MF_MT_SUBTYPE,
                                              &subtype);
            int is_float = SUCCEEDED(h3) &&
                           memcmp(&subtype, &MFAudioFormat_Float,
                                  sizeof(GUID)) == 0;
            log_msg("decoded subtype is float32: %d (hr 0x%08lX)",
                    is_float, (unsigned long)h3);
            cur->lpVtbl->Release(cur);
            if (!is_float) {
                snprintf(err_msg, sizeof(err_msg),
                         "decoded format is not float32 PCM");
                outcome = OUT_ERROR;
                goto done;
            }
        }
    }
    const int src_frame_bytes = src_channels * 4;   /* float32 */

    /* 5. Publish as loaded and announce STATE. */
    int start_paused;
    EnterCriticalSection(&g_pb_cs);
    g_client = w.client;
    g_client_started = 0;
    if (gen == g_generation) {
        g_loaded = 1;
        g_loaded_gen = gen;
        g_pos_ms = 0;
        g_dur_ms = dur_ms;
    }
    start_paused = g_paused;
    LeaveCriticalSection(&g_pb_cs);
    if (!gen_current(gen)) goto done;
    log_msg("playback start gen=%ld videoId=%s rate=%d dest=%s/%dch "
            "paused=%d", gen, id, w.sample_rate,
            w.dest_is_float ? "float32" : "int16", w.dest_channels,
            start_paused);
    send_state(!start_paused, 0, dur_ms, id, title, artist);

    /* 6. Render loop. */
    {
        uint64_t frames_written = 0;
        int eof = 0;
        int read_error = 0;
        int first_sample = 1;
        IMFSample *sample = NULL;
        IMFMediaBuffer *mbuf = NULL;
        BYTE *data = NULL;
        DWORD data_len = 0, data_off = 0;

        while (gen_current(gen)) {
            int paused;
            EnterCriticalSection(&g_pb_cs);
            paused = g_paused;
            LeaveCriticalSection(&g_pb_cs);
            if (paused) { Sleep(50); continue; }
            if (eof && !mbuf) break;

            UINT32 padding = 0;
            hr = w.client->lpVtbl->GetCurrentPadding(w.client, &padding);
            if (FAILED(hr)) {
                log_hr("IAudioClient::GetCurrentPadding", hr);
                snprintf(err_msg, sizeof(err_msg),
                         "GetCurrentPadding failed (0x%08lX)",
                         (unsigned long)hr);
                read_error = 1;
                break;
            }
            uint64_t played = frames_written > padding
                                  ? frames_written - padding : 0;
            final_pos_ms = w.sample_rate > 0
                ? (long long)(played * 1000ULL /
                              (uint64_t)w.sample_rate) : 0;
            EnterCriticalSection(&g_pb_cs);
            if (gen == g_generation) g_pos_ms = final_pos_ms;
            LeaveCriticalSection(&g_pb_cs);

            UINT32 avail = padding < w.buffer_frames
                               ? w.buffer_frames - padding : 0;
            if (avail == 0) { Sleep(10); continue; }

            if (!mbuf) {
                DWORD stream_idx = 0, flags = 0;
                LONGLONG ts = 0;
                hr = reader->lpVtbl->ReadSample(
                    reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                    0, &stream_idx, &flags, &ts, &sample);
                if (FAILED(hr)) {
                    log_hr("IMFSourceReader::ReadSample", hr);
                    if (gen_current(gen)) {
                        snprintf(err_msg, sizeof(err_msg),
                                 "ReadSample failed (0x%08lX)",
                                 (unsigned long)hr);
                        read_error = 1;
                    }
                    break;
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                    log_msg("ReadSample: ENDOFSTREAM");
                    eof = 1;
                }
                if (flags & MF_SOURCE_READERF_ERROR) {
                    log_msg("ReadSample: ERROR flag (flags=0x%08lX)",
                            (unsigned long)flags);
                    if (sample) {
                        sample->lpVtbl->Release(sample);
                        sample = NULL;
                    }
                    if (gen_current(gen)) {
                        snprintf(err_msg, sizeof(err_msg),
                                 "stream read error");
                        read_error = 1;
                    }
                    break;
                }
                if (flags & (MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED |
                             MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED |
                             MF_SOURCE_READERF_NEWSTREAM))
                    log_msg("ReadSample flags=0x%08lX (format/stream "
                            "change)", (unsigned long)flags);
                if (!sample) {
                    if (eof) break;
                    Sleep(5);
                    continue;
                }
                if (first_sample) {
                    log_msg("first sample: stream=%lu flags=0x%08lX "
                            "timestamp=%lld (100ns)",
                            (unsigned long)stream_idx,
                            (unsigned long)flags, (long long)ts);
                    first_sample = 0;
                }
                hr = sample->lpVtbl->ConvertToContiguousBuffer(sample,
                                                               &mbuf);
                if (FAILED(hr)) {
                    log_hr("IMFSample::ConvertToContiguousBuffer", hr);
                    sample->lpVtbl->Release(sample);
                    sample = NULL;
                    if (gen_current(gen)) {
                        snprintf(err_msg, sizeof(err_msg),
                                 "ConvertToContiguousBuffer failed "
                                 "(0x%08lX)", (unsigned long)hr);
                        read_error = 1;
                    }
                    break;
                }
                DWORD max_len = 0;
                hr = mbuf->lpVtbl->Lock(mbuf, &data, &max_len, &data_len);
                if (FAILED(hr)) {
                    log_hr("IMFMediaBuffer::Lock", hr);
                    mbuf->lpVtbl->Release(mbuf);
                    mbuf = NULL;
                    sample->lpVtbl->Release(sample);
                    sample = NULL;
                    if (gen_current(gen)) {
                        snprintf(err_msg, sizeof(err_msg),
                                 "buffer Lock failed (0x%08lX)",
                                 (unsigned long)hr);
                        read_error = 1;
                    }
                    break;
                }
                data_off = 0;
                if (data_len < (DWORD)src_frame_bytes) {
                    mbuf->lpVtbl->Unlock(mbuf);
                    mbuf->lpVtbl->Release(mbuf);
                    mbuf = NULL;
                    data = NULL;
                    sample->lpVtbl->Release(sample);
                    sample = NULL;
                    continue;
                }
            }

            UINT32 leftover_frames =
                (data_len - data_off) / (DWORD)src_frame_bytes;
            UINT32 frames = leftover_frames < avail ? leftover_frames
                                                    : avail;
            BYTE *dest = NULL;
            hr = w.render->lpVtbl->GetBuffer(w.render, frames, &dest);
            if (FAILED(hr) || !dest) {
                log_hr("IAudioRenderClient::GetBuffer", hr);
                if (gen_current(gen)) {
                    snprintf(err_msg, sizeof(err_msg),
                             "GetBuffer failed (0x%08lX)",
                             (unsigned long)hr);
                    read_error = 1;
                }
                break;
            }
            float gain = (float)g_volume_pct / 100.0f;
            const float *src =
                (const float *)(data + data_off);
            for (UINT32 f = 0; f < frames; f++) {
                float l = src[f * (UINT32)src_channels];
                float r = src_channels > 1
                              ? src[f * (UINT32)src_channels + 1] : l;
                for (int ch = 0; ch < w.dest_channels; ch++) {
                    float v;
                    if (w.dest_channels == 1) v = (l + r) * 0.5f;
                    else if (ch == 0) v = l;
                    else if (ch == 1) v = r;
                    else v = 0.0f;
                    v *= gain;
                    if (v > 1.0f) v = 1.0f;
                    if (v < -1.0f) v = -1.0f;
                    if (w.dest_is_float) {
                        ((float *)dest)[f * (UINT32)w.dest_channels +
                                        (UINT32)ch] = v;
                    } else {
                        ((int16_t *)dest)[f * (UINT32)w.dest_channels +
                                          (UINT32)ch] =
                            (int16_t)(v * 32767.0f);
                    }
                }
            }
            hr = w.render->lpVtbl->ReleaseBuffer(w.render, frames, 0);
            if (FAILED(hr)) {
                log_hr("IAudioRenderClient::ReleaseBuffer", hr);
                if (gen_current(gen)) {
                    snprintf(err_msg, sizeof(err_msg),
                             "ReleaseBuffer failed (0x%08lX)",
                             (unsigned long)hr);
                    read_error = 1;
                }
                break;
            }
            data_off += frames * (DWORD)src_frame_bytes;
            frames_written += frames;
            if (data_len - data_off < (DWORD)src_frame_bytes) {
                mbuf->lpVtbl->Unlock(mbuf);
                mbuf->lpVtbl->Release(mbuf);
                mbuf = NULL;
                data = NULL;
                sample->lpVtbl->Release(sample);
                sample = NULL;
            }
            ensure_client_started(gen, w.client);
        }

        if (mbuf) {
            mbuf->lpVtbl->Unlock(mbuf);
            mbuf->lpVtbl->Release(mbuf);
        }
        if (sample) sample->lpVtbl->Release(sample);

        /* 7. Drain the render buffer after EOF. */
        if (eof && !read_error && gen_current(gen) &&
            frames_written > 0) {
            ULONGLONG drain_start = GetTickCount64();
            int drain_timed_out = 0;
            while (gen_current(gen)) {
                int paused;
                EnterCriticalSection(&g_pb_cs);
                paused = g_paused;
                LeaveCriticalSection(&g_pb_cs);
                if (paused) {
                    drain_start = GetTickCount64();
                    Sleep(50);
                    continue;
                }
                ensure_client_started(gen, w.client);
                UINT32 padding = 0;
                hr = w.client->lpVtbl->GetCurrentPadding(w.client,
                                                         &padding);
                if (FAILED(hr)) {
                    log_hr("GetCurrentPadding (drain)", hr);
                    break;
                }
                uint64_t played = frames_written > padding
                                      ? frames_written - padding : 0;
                final_pos_ms = w.sample_rate > 0
                    ? (long long)(played * 1000ULL /
                                  (uint64_t)w.sample_rate) : 0;
                EnterCriticalSection(&g_pb_cs);
                if (gen == g_generation) g_pos_ms = final_pos_ms;
                LeaveCriticalSection(&g_pb_cs);
                if (padding == 0) break;
                if (GetTickCount64() - drain_start > 15000) {
                    log_msg("drain timed out after 15s, padding=%lu",
                            (unsigned long)padding);
                    drain_timed_out = 1;
                    break;
                }
                Sleep(20);
            }
            (void)drain_timed_out;
        }

        if (read_error && gen_current(gen)) outcome = OUT_ERROR;
        else if (eof && gen_current(gen)) outcome = OUT_ENDED;
        else outcome = OUT_SILENT;
        log_msg("playback loop exit gen=%ld eof=%d read_error=%d "
                "frames_written=%llu final_pos_ms=%lld outcome=%d",
                gen, eof, read_error,
                (unsigned long long)frames_written, final_pos_ms,
                (int)outcome);
    }

done:
    /* Unpublish shared pointers before releasing anything. */
    {
        int was_started = 0;
        EnterCriticalSection(&g_pb_cs);
        if (g_client == w.client && w.client) {
            was_started = g_client_started;
            g_client = NULL;
            g_client_started = 0;
        }
        if (g_reader == reader && reader) g_reader = NULL;
        if (g_loaded_gen == gen) {
            g_loaded = 0;
            g_loaded_gen = -1;
        }
        LeaveCriticalSection(&g_pb_cs);
        if (was_started && w.client) {
            hr = w.client->lpVtbl->Stop(w.client);
            log_hr("IAudioClient::Stop (cleanup)", hr);
            hr = w.client->lpVtbl->Reset(w.client);
            log_hr("IAudioClient::Reset (cleanup)", hr);
        }
    }
    if (reader) reader->lpVtbl->Release(reader);
    wasapi_release(&w);
    free(wurl);
    free(url);
    free(out);

    if (outcome == OUT_ENDED) {
        long long end_pos = dur_ms > 0 ? dur_ms : final_pos_ms;
        log_msg("playback ended videoId=%s", id);
        EnterCriticalSection(&g_seq_cs);
        char cid[128];
        sanitize_copy(cid, sizeof(cid), id);
        sendf_raw("ENDED\t%s", cid);
        char ct[512], ca[512];
        sanitize_copy(ct, sizeof(ct), title);
        sanitize_copy(ca, sizeof(ca), artist);
        sendf_raw("STATE\t0\t%lld\t%lld\t%s\t%s\t%s",
                  end_pos, dur_ms > 0 ? dur_ms : end_pos, cid, ct, ca);
        LeaveCriticalSection(&g_seq_cs);
    } else if (outcome == OUT_ERROR) {
        log_msg("playback error videoId=%s: %s", id, err_msg);
        send_err(err_msg[0] ? err_msg : "playback failed");
        send_state(0, 0, dur_ms, id, title, artist);
    } else {
        log_msg("playback superseded/stopped gen=%ld videoId=%s "
                "(no ENDED)", gen, id);
    }
}

static DWORD WINAPI playback_thread(LPVOID unused)
{
    (void)unused;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    log_hr("CoInitializeEx(MTA) playback thread", hr);
    for (;;) {
        char id[128], title[512], artist[512];
        LONG gen;
        EnterCriticalSection(&g_pb_cs);
        if (!g_has_pending) {
            LeaveCriticalSection(&g_pb_cs);
            WaitForSingleObject(g_pending_event, INFINITE);
            continue;
        }
        copy_str(id, sizeof(id), g_pend_id);
        copy_str(title, sizeof(title), g_pend_title);
        copy_str(artist, sizeof(artist), g_pend_artist);
        g_has_pending = 0;
        copy_str(g_cur_id, sizeof(g_cur_id), id);
        copy_str(g_cur_title, sizeof(g_cur_title), title);
        copy_str(g_cur_artist, sizeof(g_cur_artist), artist);
        g_dur_ms = 0;
        g_pos_ms = 0;
        g_busy = 1;
        gen = g_generation;
        g_busy_gen = gen;
        LeaveCriticalSection(&g_pb_cs);

        play_track(gen, id, title, artist);

        EnterCriticalSection(&g_pb_cs);
        if (g_busy_gen == gen) {
            g_busy = 0;
            g_busy_gen = -1;
        }
        LeaveCriticalSection(&g_pb_cs);
    }
    return 0;
}

static DWORD WINAPI state_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        Sleep(500);
        if (!g_client_connected) continue;
        char id[128], title[512], artist[512];
        long long pos, dur;
        int playing;
        EnterCriticalSection(&g_pb_cs);
        if (!g_loaded || g_loaded_gen != g_generation) {
            LeaveCriticalSection(&g_pb_cs);
            continue;
        }
        copy_str(id, sizeof(id), g_cur_id);
        copy_str(title, sizeof(title), g_cur_title);
        copy_str(artist, sizeof(artist), g_cur_artist);
        pos = g_pos_ms;
        dur = g_dur_ms;
        playing = !g_paused;
        LeaveCriticalSection(&g_pb_cs);
        send_state(playing, pos, dur, id, title, artist);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Synced lyrics (syllable/word) from Minilyrics-Android providers     */
/* Order subset: Unison (TTML), Apple/paxsenix (TTML), LRCLIB (LRC).  */
/* ------------------------------------------------------------------ */
#include <winhttp.h>

#define SYNC_MAX_LINES 220
#define SYNC_MAX_WORDS 48
typedef struct { int start_ms, end_ms; char text[64]; } SyncWordH;
typedef struct { int start_ms, end_ms, nwords; SyncWordH words[SYNC_MAX_WORDS]; } SyncLineH;

static char *http_get(const wchar_t *host, const wchar_t *path)
{
    char *out = NULL;
    size_t cap = 0, len = 0;
    HINTERNET ses = WinHttpOpen(L"YTMusicRadio/0.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = NULL, req = NULL;
    if (!ses) return NULL;
    WinHttpSetTimeouts(ses, 7000, 7000, 7000, 7000);
    con = WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (con)
        req = WinHttpOpenRequest(con, L"GET", path, NULL,
                                 WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 WINHTTP_FLAG_SECURE);
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                  WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(req, NULL)) {
        DWORD status = 0, slen = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE |
                            WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &slen,
                            WINHTTP_NO_HEADER_INDEX);
        if (status >= 200 && status < 300) {
            for (;;) {
                DWORD avail = 0, got = 0;
                if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0)
                    break;
                if (len + avail + 1 > cap) {
                    cap = (len + avail + 1) * 2;
                    out = (char *)realloc(out, cap);
                    if (!out) break;
                }
                if (!WinHttpReadData(req, out + len, avail, &got) || !got)
                    break;
                len += got;
                if (len > 4u * 1024u * 1024u) break;
            }
            if (out) out[len] = '\0';
        } else {
            log_msg("lyrics http status=%lu", (unsigned long)status);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return out;
}

static void url_encode(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)in;
    for (; *p && o + 4 < cap; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
            *p == '.' || *p == '~')
            out[o++] = (char)*p;
        else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = '\0';
}

static void to_wide(const char *in, wchar_t *out, size_t cap)
{
    MultiByteToWideChar(CP_UTF8, 0, in, -1, out, (int)cap);
    out[cap - 1] = L'\0';
}

/* Extract a JSON string value for "key":"..." and unescape it. */
static char *json_string(const char *json, const char *key)
{
    char pat[80];
    const char *p;
    char *out;
    size_t cap = 4096, len = 0;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p) return NULL;
    p = strchr(p + strlen(pat), ':');
    if (!p) return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return NULL;
    p++;
    out = (char *)malloc(cap);
    if (!out) return NULL;
    while (*p && *p != '"') {
        char tmp[8];
        int tn = 0;
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': tmp[tn++] = '\n'; break;
            case 't': tmp[tn++] = '\t'; break;
            case 'r': tmp[tn++] = '\r'; break;
            case 'u': {
                unsigned int cp = 0;
                int i;
                for (i = 0; i < 4 && isxdigit((unsigned char)p[1 + i]); i++) {
                    char c = p[1 + i];
                    cp = cp * 16 + (c <= '9' ? c - '0' :
                                    (c | 32) - 'a' + 10);
                }
                p += i;
                if (cp < 0x80) tmp[tn++] = (char)cp;
                else if (cp < 0x800) {
                    tmp[tn++] = (char)(0xC0 | (cp >> 6));
                    tmp[tn++] = (char)(0x80 | (cp & 63));
                } else {
                    tmp[tn++] = (char)(0xE0 | (cp >> 12));
                    tmp[tn++] = (char)(0x80 | ((cp >> 6) & 63));
                    tmp[tn++] = (char)(0x80 | (cp & 63));
                }
                break;
            }
            default: tmp[tn++] = *p; break;
            }
            p++;
        } else {
            tmp[tn++] = *p++;
        }
        if (len + tn + 1 > cap) {
            cap *= 2;
            out = (char *)realloc(out, cap);
            if (!out) return NULL;
        }
        memcpy(out + len, tmp, tn);
        len += tn;
    }
    out[len] = '\0';
    return out;
}

/* "1:23.456" / "01:02:03.4" / "83.4" -> ms, -1 on failure */
static int parse_ttml_time(const char *s)
{
    double parts[3] = {0, 0, 0};
    int n = 0;
    const char *p = s;
    while (n < 3) {
        char *end;
        parts[n] = strtod(p, &end);
        if (end == p) return -1;
        n++;
        if (*end == ':') { p = end + 1; continue; }
        break;
    }
    if (n == 1) return (int)(parts[0] * 1000);
    if (n == 2) return (int)((parts[0] * 60 + parts[1]) * 1000);
    return (int)(((parts[0] * 60 + parts[1]) * 60 + parts[2]) * 1000);
}

static int attr_time(const char *tag, const char *attr)
{
    char pat[24], val[40];
    const char *p;
    size_t i = 0;
    snprintf(pat, sizeof(pat), "%s=\"", attr);
    p = strstr(tag, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p && *p != '"' && i + 1 < sizeof(val))
        val[i++] = *p++;
    val[i] = '\0';
    return parse_ttml_time(val);
}

static void xml_unescape(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (!strncmp(r, "&amp;", 5)) { *w++ = '&'; r += 5; }
        else if (!strncmp(r, "&lt;", 4)) { *w++ = '<'; r += 4; }
        else if (!strncmp(r, "&gt;", 4)) { *w++ = '>'; r += 4; }
        else if (!strncmp(r, "&quot;", 6)) { *w++ = '"'; r += 6; }
        else if (!strncmp(r, "&apos;", 6)) { *w++ = '\''; r += 6; }
        else *w++ = *r++;
    }
    *w = '\0';
}

static void sync_add_word(SyncLineH *l, int start, int end, const char *text)
{
    SyncWordH *w;
    char clean[64];
    int trailing_space = 0;
    {
        size_t tn = strlen(text);
        if (tn && (text[tn-1] == ' ' || text[tn-1] == '\t'))
            trailing_space = 1;
    }
    /* trim */
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r')
        text++;
    sanitize_copy(clean, sizeof(clean), text);
    {
        size_t n = strlen(clean);
        while (n && (clean[n-1] == ' ' || clean[n-1] == '\t'))
            clean[--n] = '\0';
        if (trailing_space && n && n + 1 < sizeof(clean)) {
            clean[n] = ' ';
            clean[n + 1] = '\0';
        }
    }
    if (!clean[0] || l->nwords >= SYNC_MAX_WORDS)
        return;
    w = &l->words[l->nwords++];
    w->start_ms = start;
    w->end_ms = end > start ? end : start + 200;
    copy_str(w->text, sizeof(w->text), clean);
}

/* Parse TTML <p begin end><span begin end>word</span>...</p> lines.
   Background spans (ttm:role="x-bg") are skipped. */
static int parse_ttml(const char *ttml, SyncLineH *lines)
{
    int count = 0;
    const char *p = ttml;
    while (count < SYNC_MAX_LINES && (p = strstr(p, "<p ")) != NULL) {
        const char *tag_end = strchr(p, '>');
        const char *line_end;
        SyncLineH *l;
        int ls, le;
        if (!tag_end) break;
        {
            char tag[512];
            size_t tl = (size_t)(tag_end - p);
            if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
            memcpy(tag, p, tl); tag[tl] = '\0';
            ls = attr_time(tag, "begin");
            le = attr_time(tag, "end");
        }
        line_end = strstr(tag_end, "</p>");
        if (!line_end) break;
        l = &lines[count];
        memset(l, 0, sizeof(*l));
        l->start_ms = ls < 0 ? 0 : ls;
        l->end_ms = le < 0 ? l->start_ms + 3000 : le;
        {
            const char *q = tag_end + 1;
            while (q < line_end) {
                const char *span_at = strstr(q, "<span");
                const char *scan;
                if (!span_at || span_at >= line_end)
                    break;
                /* a space text node between spans ends the word */
                for (scan = q; scan < span_at; scan++) {
                    if (*scan == ' ' && l->nwords > 0) {
                        SyncWordH *pw = &l->words[l->nwords - 1];
                        size_t pn = strlen(pw->text);
                        if (pn && pw->text[pn-1] != ' ' &&
                            pn + 1 < sizeof(pw->text)) {
                            pw->text[pn] = ' ';
                            pw->text[pn + 1] = '\0';
                        }
                    }
                }
                q = span_at;
                const char *st_end = strchr(q, '>');
                const char *close;
                char tag[512];
                size_t tl;
                int ws, we, is_bg;
                if (!st_end || st_end > line_end) break;
                tl = (size_t)(st_end - q);
                if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
                memcpy(tag, q, tl); tag[tl] = '\0';
                is_bg = strstr(tag, "x-bg") != NULL;
                ws = attr_time(tag, "begin");
                we = attr_time(tag, "end");
                close = strstr(st_end, "</span>");
                if (!close || close > line_end) break;
                if (!is_bg && ws >= 0) {
                    char text[256];
                    size_t xn = (size_t)(close - (st_end + 1));
                    /* strip nested tags inside the span text */
                    char raw[512];
                    size_t ri, wi = 0;
                    if (xn >= sizeof(raw)) xn = sizeof(raw) - 1;
                    memcpy(raw, st_end + 1, xn); raw[xn] = '\0';
                    for (ri = 0; raw[ri] && wi + 1 < sizeof(text); ri++) {
                        if (raw[ri] == '<') {
                            while (raw[ri] && raw[ri] != '>') ri++;
                            if (!raw[ri]) break;
                            continue;
                        }
                        text[wi++] = raw[ri];
                    }
                    text[wi] = '\0';
                    xml_unescape(text);
                    sync_add_word(l, ws, we < 0 ? ws + 300 : we, text);
                }
                q = close + 7;
            }
        }
        if (l->nwords > 0)
            count++;
        p = line_end + 4;
    }
    return count;
}

/* LRC line-synced; words estimated evenly across the line. */
static int parse_lrc(const char *lrc, SyncLineH *lines)
{
    int count = 0;
    const char *p = lrc;
    while (*p && count < SYNC_MAX_LINES) {
        const char *nl = strchr(p, '\n');
        char row[1024];
        size_t rl = nl ? (size_t)(nl - p) : strlen(p);
        int mm, ss, frac = 0;
        char *body;
        if (rl >= sizeof(row)) rl = sizeof(row) - 1;
        memcpy(row, p, rl); row[rl] = '\0';
        p = nl ? nl + 1 : p + strlen(p);
        if (sscanf(row, "[%d:%d.%d]", &mm, &ss, &frac) < 2)
            continue;
        body = strchr(row, ']');
        if (!body) continue;
        body++;
        while (*body == ' ') body++;
        if (!*body) continue;
        {
            SyncLineH *l = &lines[count];
            memset(l, 0, sizeof(*l));
            l->start_ms = (mm * 60 + ss) * 1000 +
                          (frac < 100 ? frac * 10 : frac);
            l->end_ms = l->start_ms + 3500;
            /* store whole line as one word for now; timings fixed below */
            sync_add_word(l, l->start_ms, l->end_ms, body);
            if (l->nwords > 0)
                count++;
        }
    }
    /* line end = next start; split words evenly by length */
    {
        int i;
        for (i = 0; i < count; i++) {
            SyncLineH *l = &lines[i];
            char full[512];
            int span, total_len = 0, acc = 0;
            char *save = NULL, *tok;
            if (i + 1 < count && lines[i + 1].start_ms > l->start_ms)
                l->end_ms = lines[i + 1].start_ms;
            copy_str(full, sizeof(full), l->words[0].text);
            l->nwords = 0;
            span = l->end_ms - l->start_ms;
            {
                char tmp[512];
                copy_str(tmp, sizeof(tmp), full);
                for (tok = strtok_s(tmp, " ", &save); tok;
                     tok = strtok_s(NULL, " ", &save))
                    total_len += (int)strlen(tok) + 1;
            }
            save = NULL;
            for (tok = strtok_s(full, " ", &save); tok;
                 tok = strtok_s(NULL, " ", &save)) {
                int wl = (int)strlen(tok) + 1;
                int ws = l->start_ms +
                         (total_len ? span * acc / total_len : 0);
                acc += wl;
                int we = l->start_ms +
                         (total_len ? span * acc / total_len : span);
                {
                    char toksp[80];
                    snprintf(toksp, sizeof(toksp), "%s ", tok);
                    sync_add_word(l, ws, we, toksp);
                }
            }
        }
    }
    return count;
}

static void clean_title_artist(const char *title, const char *subtitle,
                               char *ct, size_t ctcap,
                               char *ca, size_t cacap)
{
    char *p;
    copy_str(ct, ctcap, title);
    /* strip (Official ...) / [..] suffixes */
    for (p = ct; *p; p++) {
        if (*p == '(' || *p == '[') {
            *p = '\0';
            break;
        }
    }
    {
        size_t n = strlen(ct);
        while (n && (ct[n-1] == ' ' || ct[n-1] == '-'))
            ct[--n] = '\0';
    }
    copy_str(ca, cacap, subtitle);
    /* artist is before the bullet separator in YTM subtitles */
    p = strstr(ca, "\xE2\x80\xA2");
    if (p) *p = '\0';
    {
        size_t n = strlen(ca);
        while (n && ca[n-1] == ' ')
            ca[--n] = '\0';
    }
}

typedef struct {
    char id[128], title[512], artist[512];
    LONG gen;
} LyricsJob;

static DWORD WINAPI lyrics_thread(LPVOID arg)
{
    LyricsJob *job = (LyricsJob *)arg;
    char ct[256], ca[256], et[768], ea[768], path_a[1800];
    wchar_t path_w[1800];
    SyncLineH *lines = (SyncLineH *)calloc(SYNC_MAX_LINES, sizeof(SyncLineH));
    int count = 0;
    const char *provider = "";
    clean_title_artist(job->title, job->artist, ct, sizeof(ct),
                       ca, sizeof(ca));
    url_encode(ct, et, sizeof(et));
    url_encode(ca, ea, sizeof(ea));
    log_msg("lyrics fetch: title=%s artist=%s", ct, ca);

    /* 1. Unison TTML (word timing) */
    if (!count) {
        char *body;
        snprintf(path_a, sizeof(path_a), "/lyrics?song=%s&artist=%s", et, ea);
        to_wide(path_a, path_w, 1800);
        body = http_get(L"unison.boidu.dev", path_w);
        if (body) {
            char *ttml = json_string(body, "lyrics");
            if (ttml) {
                count = parse_ttml(ttml, lines);
                if (count) provider = "Unison";
                free(ttml);
            }
            free(body);
        }
    }
    /* 2. Apple via iTunes search + paxsenix TTML */
    if (!count) {
        char *body;
        snprintf(path_a, sizeof(path_a),
                 "/search?term=%s%%20%s&entity=song&limit=5", et, ea);
        to_wide(path_a, path_w, 1800);
        body = http_get(L"itunes.apple.com", path_w);
        if (body) {
            const char *tp = strstr(body, "\"trackId\":");
            if (tp) {
                long long tid = strtoll(tp + 10, NULL, 10);
                char *b2;
                snprintf(path_a, sizeof(path_a),
                         "/apple-music/lyrics?id=%lld", tid);
                to_wide(path_a, path_w, 1800);
                b2 = http_get(L"lyrics.paxsenix.org", path_w);
                if (b2) {
                    char *ttml = json_string(b2, "ttmlContent");
                    if (ttml) {
                        count = parse_ttml(ttml, lines);
                        if (count) provider = "Apple";
                        free(ttml);
                    }
                    free(b2);
                }
            }
            free(body);
        }
    }
    /* 3. LRCLIB synced LRC */
    if (!count) {
        char *body;
        snprintf(path_a, sizeof(path_a), "/api/search?q=%s%%20%s", et, ea);
        to_wide(path_a, path_w, 1800);
        body = http_get(L"lrclib.net", path_w);
        if (body) {
            char *lrc = json_string(body, "syncedLyrics");
            if (lrc) {
                count = parse_lrc(lrc, lines);
                if (count) provider = "LRCLIB";
                free(lrc);
            }
            free(body);
        }
    }

    log_msg("lyrics fetch done: %d lines provider=%s", count, provider);
    if (count > 0 && job->gen == g_generation) {
        int i, j;
        EnterCriticalSection(&g_seq_cs);
        sendf_raw("SYNC_BEGIN\t%s\t%s", provider, job->id);
        for (i = 0; i < count; i++) {
            sendf_raw("SLINE\t%d\t%d", lines[i].start_ms, lines[i].end_ms);
            for (j = 0; j < lines[i].nwords; j++) {
                char clean[64];
                sanitize_copy(clean, sizeof(clean), lines[i].words[j].text);
                sendf_raw("SWORD\t%d\t%d\t%s",
                          lines[i].words[j].start_ms,
                          lines[i].words[j].end_ms, clean);
            }
        }
        sendf_raw("SYNC_END\t%d", count);
        LeaveCriticalSection(&g_seq_cs);
    }
    free(lines);
    free(job);
    return 0;
}

static void start_lyrics_fetch(const char *id, const char *title,
                               const char *artist, LONG gen)
{
    LyricsJob *job = (LyricsJob *)calloc(1, sizeof(LyricsJob));
    HANDLE th;
    if (!job) return;
    copy_str(job->id, sizeof(job->id), id);
    copy_str(job->title, sizeof(job->title), title);
    copy_str(job->artist, sizeof(job->artist), artist);
    job->gen = gen;
    th = CreateThread(NULL, 0, lyrics_thread, job, 0, NULL);
    if (th) CloseHandle(th);
    else free(job);
}

static void cmd_play(const char *id, const char *title, const char *artist)
{
    char cid[128];
    sanitize_copy(cid, sizeof(cid), id);
    EnterCriticalSection(&g_pb_cs);
    g_generation++;
    copy_str(g_pend_id, sizeof(g_pend_id), id);
    copy_str(g_pend_title, sizeof(g_pend_title), title);
    copy_str(g_pend_artist, sizeof(g_pend_artist), artist);
    g_has_pending = 1;
    g_paused = 0;
    LONG gen = g_generation;
    LeaveCriticalSection(&g_pb_cs);
    log_msg("PLAY queued gen=%ld videoId=%s", gen, cid);
    start_lyrics_fetch(id, title, artist, gen);
    flush_reader();              /* unblock the replaced track, if any */
    sendf("LOADING\t%s", cid);
    SetEvent(g_pending_event);
}

static void cmd_stop(void)
{
    char id[128], title[512], artist[512];
    long long dur;
    EnterCriticalSection(&g_pb_cs);
    if (g_has_pending) {
        copy_str(id, sizeof(id), g_pend_id);
        copy_str(title, sizeof(title), g_pend_title);
        copy_str(artist, sizeof(artist), g_pend_artist);
        dur = 0;
    } else {
        copy_str(id, sizeof(id), g_cur_id);
        copy_str(title, sizeof(title), g_cur_title);
        copy_str(artist, sizeof(artist), g_cur_artist);
        dur = g_dur_ms;
    }
    g_generation++;
    g_has_pending = 0;
    g_paused = 0;
    if (g_client && g_client_started) {
        HRESULT hr = g_client->lpVtbl->Stop(g_client);
        log_hr("IAudioClient::Stop (STOP command)", hr);
        g_client_started = 0;
    }
    LeaveCriticalSection(&g_pb_cs);
    log_msg("STOP videoId=%s", id);
    flush_reader();
    send_state(0, 0, dur, id, title, artist);
}

/* pause=1 PAUSE, pause=0 RESUME, pause=-1 TOGGLE. */
static void cmd_pause_resume(int pause)
{
    int now_paused, has_track;
    EnterCriticalSection(&g_pb_cs);
    has_track = g_has_pending ||
                (g_busy && g_busy_gen == g_generation) ||
                (g_loaded && g_loaded_gen == g_generation);
    if (pause < 0) {
        if (has_track) g_paused = !g_paused;
    } else {
        g_paused = pause;
    }
    now_paused = g_paused;
    if (g_client && g_loaded && g_loaded_gen == g_generation) {
        if (now_paused && g_client_started) {
            HRESULT hr = g_client->lpVtbl->Stop(g_client);
            log_hr("IAudioClient::Stop (pause)", hr);
            g_client_started = 0;
        } else if (!now_paused && !g_client_started) {
            HRESULT hr = g_client->lpVtbl->Start(g_client);
            log_hr("IAudioClient::Start (resume)", hr);
            if (SUCCEEDED(hr)) g_client_started = 1;
        }
    }
    LeaveCriticalSection(&g_pb_cs);
    log_msg("%s -> paused=%d has_track=%d",
            pause < 0 ? "TOGGLE" : (pause ? "PAUSE" : "RESUME"),
            now_paused, has_track);
    send_state_snapshot(has_track ? !now_paused : 0, 0);
}

static void handle_command(char *line)
{
    char logbuf[220];
    sanitize_copy(logbuf, sizeof(logbuf), line);
    /* Restore tabs in the log copy for readability: sanitize turned
     * them into spaces, which is fine. */
    log_msg("command: %.200s", logbuf);

    char *f[8];
    int nf = split_tabs(line, f, 8);
    const char *cmd = f[0];

    if (strcmp(cmd, "PING") == 0) {
        sendf("PONG\t1");
    } else if (strcmp(cmd, "SEARCH") == 0) {
        if (nf < 2 || !f[1][0]) send_err("SEARCH needs a query");
        else do_list("search", f[1], "search", f[1], "songs", 1);
    } else if (strcmp(cmd, "SEARCHPL") == 0) {
        if (nf < 2 || !f[1][0]) send_err("SEARCHPL needs a query");
        else do_list("searchpl", f[1], "search", f[1], "playlists", 0);
    } else if (strcmp(cmd, "PLAYLIST") == 0) {
        if (nf < 2 || !f[1][0]) send_err("PLAYLIST needs an id");
        else do_list("playlist", f[1], "playlist", f[1], NULL, 1);
    } else if (strcmp(cmd, "RADIO") == 0) {
        if (nf < 2 || !f[1][0]) send_err("RADIO needs a videoId");
        else do_list("radio", f[1], "radio", f[1], NULL, 1);
    } else if (strcmp(cmd, "CHARTS") == 0) {
        do_list("charts", "", "charts", NULL, NULL, 1);
    } else if (strcmp(cmd, "LYRICS") == 0) {
        if (nf < 2 || !f[1][0]) send_err("LYRICS needs a videoId");
        else do_lyrics(f[1]);
    } else if (strcmp(cmd, "PLAY") == 0) {
        if (nf < 2 || !f[1][0]) send_err("PLAY needs a videoId");
        else cmd_play(f[1], nf > 2 ? f[2] : "", nf > 3 ? f[3] : "");
    } else if (strcmp(cmd, "PAUSE") == 0) {
        cmd_pause_resume(1);
    } else if (strcmp(cmd, "RESUME") == 0) {
        cmd_pause_resume(0);
    } else if (strcmp(cmd, "TOGGLE") == 0) {
        cmd_pause_resume(-1);
    } else if (strcmp(cmd, "STOP") == 0) {
        cmd_stop();
    } else if (strcmp(cmd, "VOLUME") == 0) {
        if (nf < 2) {
            send_err("VOLUME needs a value");
        } else {
            long v = strtol(f[1], NULL, 10);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            InterlockedExchange(&g_volume_pct, (LONG)v);
            log_msg("volume set to %ld", v);
        }
    } else if (cmd[0] == '\0') {
        /* Ignore empty lines. */
    } else {
        char msg[160];
        char clean[96];
        sanitize_copy(clean, sizeof(clean), cmd);
        snprintf(msg, sizeof(msg), "unknown command: %s", clean);
        send_err(msg);
    }
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */
static void load_config(void)
{
    char path[MAX_PATH];
    join_path(path, sizeof(path), g_exe_dir, "config.ini");
    FILE *fp = fopen(path, "r");
    if (!fp) {
        log_msg("config.ini not found (%s), using defaults "
                "(volume=80, no cookie file)", path);
        return;
    }
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim(line);
        if (!s[0] || s[0] == ';' || s[0] == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);
        size_t vl = strlen(val);
        if (vl >= 2 && val[0] == '"' && val[vl - 1] == '"') {
            val[vl - 1] = '\0';
            val++;
        }
        if (strcmp(key, "cookie_file") == 0) {
            if (!val[0]) {
                g_cookie_file[0] = '\0';
            } else if ((isalpha((unsigned char)val[0]) && val[1] == ':') ||
                       (val[0] == '\\' && val[1] == '\\')) {
                copy_str(g_cookie_file, sizeof(g_cookie_file), val);
            } else {
                join_path(g_cookie_file, sizeof(g_cookie_file),
                          g_exe_dir, val);
            }
        } else if (strcmp(key, "volume") == 0) {
            long v = strtol(val, NULL, 10);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            InterlockedExchange(&g_volume_pct, (LONG)v);
        } else {
            log_msg("config.ini: ignoring unknown key '%s'", key);
        }
    }
    fclose(fp);
    log_msg("config loaded: volume=%ld cookie_file=%s",
            (long)g_volume_pct,
            g_cookie_file[0] ? g_cookie_file : "(none)");
}

/* ------------------------------------------------------------------ */
/* Pipe server                                                         */
/* ------------------------------------------------------------------ */
/* Serve one connected client until it disconnects. */
static void serve_client(HANDLE pipe)
{
    char chunk[4096];
    char line[MAX_LINE + 1];
    int line_len = 0;
    int discarding = 0;
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);

    for (;;) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD got = 0;
        BOOL r = ReadFile(pipe, chunk, sizeof(chunk), &got, &ov);
        if (!r) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                if (!GetOverlappedResult(pipe, &ov, &got, TRUE)) {
                    log_msg("pipe read ended: GetLastError=%lu",
                            (unsigned long)GetLastError());
                    break;
                }
            } else {
                log_msg("pipe read ended: GetLastError=%lu",
                        (unsigned long)err);
                break;
            }
        }
        log_msg("pipe read chunk: %lu bytes", (unsigned long)got);
        if (got == 0) {
            log_msg("pipe read: client closed the pipe");
            break;
        }
        for (DWORD i = 0; i < got; i++) {
            char c = chunk[i];
            if (c == '\n') {
                if (discarding) {
                    discarding = 0;
                    line_len = 0;
                    send_err("line too long");
                    continue;
                }
                line[line_len] = '\0';
                while (line_len > 0 && line[line_len - 1] == '\r')
                    line[--line_len] = '\0';
                handle_command(line);
                line_len = 0;
            } else if (!discarding) {
                if (line_len < MAX_LINE) {
                    line[line_len++] = c;
                } else {
                    discarding = 1;
                    log_msg("pipe line exceeds %d bytes, discarding",
                            MAX_LINE);
                }
            }
        }
    }
    if (ev) CloseHandle(ev);
}

int main(void)
{
    InitializeCriticalSection(&g_log_cs);
    InitializeCriticalSection(&g_pipe_cs);
    InitializeCriticalSection(&g_seq_cs);
    InitializeCriticalSection(&g_it_cs);
    InitializeCriticalSection(&g_pb_cs);

    char exe_path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe_path, sizeof(exe_path));
    if (n == 0 || n >= sizeof(exe_path)) {
        copy_str(g_exe_dir, sizeof(g_exe_dir), ".");
    } else {
        copy_str(g_exe_dir, sizeof(g_exe_dir), exe_path);
        char *slash = strrchr(g_exe_dir, '\\');
        if (!slash) slash = strrchr(g_exe_dir, '/');
        if (slash) *slash = '\0';
        else copy_str(g_exe_dir, sizeof(g_exe_dir), ".");
    }

    char log_path[MAX_PATH];
    join_path(log_path, sizeof(log_path), g_exe_dir, "ytm-helper.log");
    g_log_file = fopen(log_path, "a");
    log_msg("ytm-helper v0.2.3 starting, exe_dir=%s log=%s%s",
            g_exe_dir, log_path,
            g_log_file ? "" : " (could not open log file!)");
    log_msg("pipe name: %s", PIPE_NAME);

    load_config();

    char dll_path[MAX_PATH];
    join_path(dll_path, sizeof(dll_path), g_exe_dir, "innertube.dll");
    HMODULE dll = LoadLibraryA(dll_path);
    if (!dll) {
        log_msg("LoadLibraryA(%s) FAILED: GetLastError=%lu",
                dll_path, (unsigned long)GetLastError());
    } else {
        log_msg("LoadLibraryA(%s) ok, module=%p", dll_path, (void *)dll);
        FARPROC proc = GetProcAddress(dll, "it_call");
        if (!proc) {
            log_msg("GetProcAddress(it_call) FAILED: GetLastError=%lu",
                    (unsigned long)GetLastError());
        } else {
            g_it_call = (it_call_fn)(void *)proc;
            log_msg("GetProcAddress(it_call) ok: %p", (void *)proc);
        }
    }

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    log_hr("CoInitializeEx(MTA) main thread", hr);
    hr = MFStartup(MF_VERSION, 0);
    log_hr("MFStartup", hr);
    if (FAILED(hr))
        log_msg("WARNING: MFStartup failed, playback will not work");

    g_pending_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE th_pb = CreateThread(NULL, 0, playback_thread, NULL, 0, NULL);
    HANDLE th_state = CreateThread(NULL, 0, state_thread, NULL, 0, NULL);
    log_msg("threads: playback=%p state=%p pending_event=%p",
            (void *)th_pb, (void *)th_state, (void *)g_pending_event);
    if (!th_pb || !g_pending_event) {
        log_msg("FATAL: could not create playback thread/event "
                "(GetLastError=%lu)", (unsigned long)GetLastError());
        return 1;
    }
    if (th_pb) CloseHandle(th_pb);
    if (th_state) CloseHandle(th_state);

    ULONGLONG idle_since = GetTickCount64();
    for (;;) {
        HANDLE pipe = CreateNamedPipeA(
            PIPE_NAME,
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 65536, 65536, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            log_msg("FATAL: CreateNamedPipeA failed: GetLastError=%lu "
                    "(another helper already running?)",
                    (unsigned long)GetLastError());
            return 1;
        }

        HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        BOOL connected = ConnectNamedPipe(pipe, &ov);
        DWORD err = connected ? 0 : GetLastError();
        if (!connected && err == ERROR_PIPE_CONNECTED) {
            connected = TRUE;
        } else if (!connected && err == ERROR_IO_PENDING) {
            for (;;) {
                DWORD wait = WaitForSingleObject(ev, 250);
                if (wait == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    if (GetOverlappedResult(pipe, &ov, &dummy, FALSE)) {
                        connected = TRUE;
                    } else {
                        log_msg("ConnectNamedPipe failed: "
                                "GetLastError=%lu",
                                (unsigned long)GetLastError());
                    }
                    break;
                }
                if (GetTickCount64() - idle_since >= IDLE_EXIT_MS) {
                    log_msg("no client for %d seconds, exiting cleanly",
                            IDLE_EXIT_MS / 1000);
                    CancelIoEx(pipe, &ov);
                    CloseHandle(pipe);
                    if (ev) CloseHandle(ev);
                    if (g_log_file) fclose(g_log_file);
                    return 0;
                }
            }
        } else if (!connected) {
            log_msg("ConnectNamedPipe failed immediately: "
                    "GetLastError=%lu", (unsigned long)err);
        }
        if (ev) CloseHandle(ev);

        if (!connected) {
            CloseHandle(pipe);
            Sleep(500);
            continue;
        }

        log_msg("client connected");
        EnterCriticalSection(&g_pipe_cs);
        g_pipe = pipe;
        InterlockedExchange(&g_client_connected, 1);
        LeaveCriticalSection(&g_pipe_cs);

        serve_client(pipe);

        log_msg("client disconnected, waiting for reconnect "
                "(exit after %ds idle)", IDLE_EXIT_MS / 1000);
        EnterCriticalSection(&g_pipe_cs);
        InterlockedExchange(&g_client_connected, 0);
        g_pipe = INVALID_HANDLE_VALUE;
        LeaveCriticalSection(&g_pipe_cs);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        idle_since = GetTickCount64();
    }
}
