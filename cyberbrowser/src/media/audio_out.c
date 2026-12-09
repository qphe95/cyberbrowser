/* audio_out.c - the sound device (audio_out.h): WASAPI, shared mode, 48 kHz stereo float. */
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <string.h>
#include "audio_out.h"

static const CLSID k_enum_clsid = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID k_enum_iid = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID k_client_iid = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID k_render_iid = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const GUID k_float_fmt = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

/* (ole32 loaded when the device is first opened, not imported: it brings user32, and the processes with
 * win32k calls disabled (the tab's, the network's) failed to start with it in the executable's imports) */
typedef HRESULT(WINAPI *CoInitFn)(LPVOID, DWORD);
typedef HRESULT(WINAPI *CoCreateFn)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
typedef void(WINAPI *CoFreeFn)(LPVOID);
static CoCreateFn g_co_create;
static CoFreeFn g_co_free;

static volatile LONG g_rate = AUDIO_OUT_RATE;
int audio_out_rate(void) { return (int)g_rate; }

static AudioOutFill g_fill;
static void *g_ud;
static HANDLE g_wake;           /* (something may play: the thread starts the device again) */
static volatile LONG g_started;

typedef struct {
    IMMDevice *dev;
    IAudioClient *client;
    IAudioRenderClient *render;
    HANDLE ev;
    UINT32 frames;              /* the device buffer's size */
} Out;

static void out_close(Out *o) {
    if (o->client) IAudioClient_Stop(o->client);
    if (o->render) IAudioRenderClient_Release(o->render);
    if (o->client) IAudioClient_Release(o->client);
    if (o->dev) IMMDevice_Release(o->dev);
    if (o->ev) CloseHandle(o->ev);
    memset(o, 0, sizeof *o);
}

static bool out_open(Out *o) {
    memset(o, 0, sizeof *o);
    IMMDeviceEnumerator *en = NULL;
    if (!g_co_create) return false;
    HRESULT hr = g_co_create(&k_enum_clsid, NULL, CLSCTX_ALL, &k_enum_iid, (void **)&en);
    if (FAILED(hr)) { fprintf(stderr, "[audio] no device enumerator: %lx\n", (unsigned long)hr); return false; }
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &o->dev);
    IMMDeviceEnumerator_Release(en);
    if (FAILED(hr)) { fprintf(stderr, "[audio] no output device: %lx\n", (unsigned long)hr); return false; }
    hr = IMMDevice_Activate(o->dev, &k_client_iid, CLSCTX_ALL, NULL, (void **)&o->client);
    if (FAILED(hr)) { fprintf(stderr, "[audio] activate: %lx\n", (unsigned long)hr); out_close(o); return false; }
    /* (at the device's mix rate: Windows' own conversion is a plain one) */
    DWORD rate = AUDIO_OUT_RATE;
    WAVEFORMATEX *mix = NULL;
    if (SUCCEEDED(IAudioClient_GetMixFormat(o->client, &mix)) && mix) {
        if (mix->nSamplesPerSec >= 8000 && mix->nSamplesPerSec <= 384000) rate = mix->nSamplesPerSec;
        if (g_co_free) g_co_free(mix);
    }
    WAVEFORMATEXTENSIBLE wf;
    memset(&wf, 0, sizeof wf);
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = 2;
    wf.Format.nSamplesPerSec = rate;
    wf.Format.wBitsPerSample = 32;
    wf.Format.nBlockAlign = 8;
    wf.Format.nAvgBytesPerSec = rate * 8;
    wf.Format.cbSize = sizeof wf - sizeof wf.Format;
    wf.Samples.wValidBitsPerSample = 32;
    wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wf.SubFormat = k_float_fmt;
    /* (40 ms of buffer; the engine converts to the device's own rate and format) */
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = IAudioClient_Initialize(o->client, AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, (WAVEFORMATEX *)&wf, NULL);
    if (FAILED(hr)) { fprintf(stderr, "[audio] initialize: %lx\n", (unsigned long)hr); out_close(o); return false; }
    if (g_rate != (LONG)rate) fprintf(stderr, "[audio] device at %lu Hz\n", (unsigned long)rate);
    InterlockedExchange(&g_rate, (LONG)rate);
    o->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!o->ev || FAILED(IAudioClient_SetEventHandle(o->client, o->ev)) || FAILED(IAudioClient_GetBufferSize(o->client, &o->frames)) ||
        FAILED(IAudioClient_GetService(o->client, &k_render_iid, (void **)&o->render))) {
        fprintf(stderr, "[audio] setup failed\n");
        out_close(o);
        return false;
    }
    return true;
}

/* Fill what the device has room for: false when it failed (the device went away). *any: something played. */
static bool out_fill(Out *o, bool *any) {
    UINT32 pad = 0;
    HRESULT hr = IAudioClient_GetCurrentPadding(o->client, &pad);
    if (FAILED(hr)) return false;
    UINT32 n = o->frames - pad;
    if (!n) return true;
    BYTE *buf = NULL;
    hr = IAudioRenderClient_GetBuffer(o->render, n, &buf);
    if (FAILED(hr)) return false;
    bool played = g_fill((float *)buf, (int)n, pad * 1000.0 / g_rate, g_ud);
    if (played) *any = true;
    hr = IAudioRenderClient_ReleaseBuffer(o->render, n, played ? 0 : AUDCLNT_BUFFERFLAGS_SILENT);
    return SUCCEEDED(hr);
}

static DWORD WINAPI out_thread(LPVOID unused) {
    (void)unused;
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    CoInitFn co_init = ole ? (CoInitFn)(void *)GetProcAddress(ole, "CoInitializeEx") : NULL;
    g_co_create = ole ? (CoCreateFn)(void *)GetProcAddress(ole, "CoCreateInstance") : NULL;
    g_co_free = ole ? (CoFreeFn)(void *)GetProcAddress(ole, "CoTaskMemFree") : NULL;
    if (!co_init || !g_co_create) { fprintf(stderr, "[audio] no ole32\n"); return 0; }
    co_init(NULL, COINIT_MULTITHREADED);
    HMODULE av = LoadLibraryW(L"avrt.dll");
    if (av) {
        typedef HANDLE(WINAPI * Set)(LPCWSTR, LPDWORD);
        Set set = (Set)(void *)GetProcAddress(av, "AvSetMmThreadCharacteristicsW");
        DWORD idx = 0;
        if (set) set(L"Audio", &idx);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }
    Out o;
    memset(&o, 0, sizeof o);
    int fails = 0;
    for (;;) {
        /* (nothing to play: the device stopped, until asked again) */
        WaitForSingleObject(g_wake, INFINITE);
        if (!o.client) {
            if (!out_open(&o)) { Sleep(fails < 5 ? 500 : 5000); fails++; SetEvent(g_wake); continue; }
            fails = 0;
            bool any = false;
            if (!out_fill(&o, &any) || FAILED(IAudioClient_Start(o.client))) { out_close(&o); Sleep(500); SetEvent(g_wake); continue; }
        } else if (FAILED(IAudioClient_Start(o.client))) {
            out_close(&o);
            SetEvent(g_wake);
            continue;
        }
        DWORD quiet_since = 0;
        for (;;) {
            WaitForSingleObject(o.ev, 200);
            bool any = false;
            if (!out_fill(&o, &any)) { out_close(&o); SetEvent(g_wake); break; }
            if (any) { quiet_since = 0; continue; }
            DWORD now = GetTickCount();
            if (!quiet_since) quiet_since = now ? now : 1;
            else if (now - quiet_since > 2000) { IAudioClient_Stop(o.client); IAudioClient_Reset(o.client); break; }
        }
    }
    return 0;
}

void audio_out_play(AudioOutFill fill, void *ud) {
    if (InterlockedCompareExchange(&g_started, 1, 0) == 0) {
        g_fill = fill;
        g_ud = ud;
        g_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE th = g_wake ? CreateThread(NULL, 0, out_thread, NULL, 0, NULL) : NULL;
        if (th) CloseHandle(th);
    }
    if (g_wake) SetEvent(g_wake);
}
