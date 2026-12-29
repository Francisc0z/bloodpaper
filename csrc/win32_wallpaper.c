// BloodPaper Win32 Desktop Injection + D3D11 + Media Foundation Zero-Copy Video Engine
// Target: Windows 10 / Windows 11 (x86_64)
// Architecture:
//   - Injects a borderless child HWND behind desktop icons via Progman -> WorkerW
//     (with Windows 11 24H2+ RaisedDesktop fallback).
//   - Creates a hardware D3D11 device + DXGI 1.2 Flip-Discard SwapChain (2 buffers).
//   - Streams compressed video directly from disk through Windows Media Foundation
//     (IMFMediaEngine + IMFDXGIDeviceManager) using DXVA2/D3D11 hardware decode.
//   - Decoded frames stay 100% in GPU VRAM via TransferVideoFrame; zero CPU RGBA buffers.
//   - On pause: halts decode, calls IDXGIDevice3::Trim(), and trims process working set.

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include "bp_bridge.h"

#include <windows.h>
#include <initguid.h>
#include <dwmapi.h>
#include <psapi.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_3.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfmediaengine.h>
#include <stdlib.h>
#include <string.h>

#define BP_MAX_MONITORS 16
#define BP_WND_CLASS L"BloodPaperSurfaceClass"

// ---------------------------------------------------------------------------
// Minimal COM IMFMediaEngineNotify implementation in pure C11
// ---------------------------------------------------------------------------

typedef struct BpMediaNotify {
    IMFMediaEngineNotifyVtbl *lpVtbl;
    LONG ref_count;
    volatile LONG ready;
    volatile LONG has_error;
} BpMediaNotify;

static HRESULT STDMETHODCALLTYPE bp_notify_qi(IMFMediaEngineNotify *This, REFIID riid, void **ppv) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IMFMediaEngineNotify)) {
        *ppv = This;
        InterlockedIncrement(&((BpMediaNotify *)This)->ref_count);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE bp_notify_addref(IMFMediaEngineNotify *This) {
    return (ULONG)InterlockedIncrement(&((BpMediaNotify *)This)->ref_count);
}

static ULONG STDMETHODCALLTYPE bp_notify_release(IMFMediaEngineNotify *This) {
    LONG r = InterlockedDecrement(&((BpMediaNotify *)This)->ref_count);
    if (r == 0) free(This);
    return (ULONG)r;
}

static HRESULT STDMETHODCALLTYPE bp_notify_event(
    IMFMediaEngineNotify *This,
    DWORD event_id,
    DWORD_PTR param1,
    DWORD param2
) {
    (void)param1;
    (void)param2;
    BpMediaNotify *self = (BpMediaNotify *)This;
    if (event_id == MF_MEDIA_ENGINE_EVENT_CANPLAY ||
        event_id == MF_MEDIA_ENGINE_EVENT_LOADEDDATA) {
        InterlockedExchange(&self->ready, 1);
    } else if (event_id == MF_MEDIA_ENGINE_EVENT_ERROR) {
        InterlockedExchange(&self->has_error, 1);
    }
    return S_OK;
}

static IMFMediaEngineNotifyVtbl g_notify_vtbl = {
    bp_notify_qi,
    bp_notify_addref,
    bp_notify_release,
    bp_notify_event
};

static BpMediaNotify *bp_notify_create(void) {
    BpMediaNotify *n = (BpMediaNotify *)calloc(1, sizeof(BpMediaNotify));
    if (!n) return NULL;
    n->lpVtbl = &g_notify_vtbl;
    n->ref_count = 1;
    return n;
}

// ---------------------------------------------------------------------------
// Surface state (one per monitor)
// ---------------------------------------------------------------------------

typedef struct BpSurface {
    HWND hwnd;
    int32_t width;
    int32_t height;
    uint32_t monitor_idx;
    uint8_t paused;

    ID3D11Device *d3d_device;
    ID3D11DeviceContext *d3d_ctx;
    IDXGISwapChain1 *swapchain;
    ID3D11Texture2D *backbuffer;
    IMFDXGIDeviceManager *dxgi_mgr;
    UINT reset_token;

    IMFMediaEngine *media_engine;
    BpMediaNotify *notify;
} BpSurface;

static int g_initialized = 0;
static HWND g_workerw = NULL;
static HMONITOR g_monitors[BP_MAX_MONITORS];
static uint32_t g_monitor_count = 0;

// ---------------------------------------------------------------------------
// Win32 WorkerW discovery (Windows 10 + Windows 11 24H2+ compatible)
// ---------------------------------------------------------------------------

static BOOL CALLBACK bp_find_workerw_cb(HWND top_hwnd, LPARAM lparam) {
    HWND shell_view = FindWindowExW(top_hwnd, NULL, L"SHELLDLL_DefView", NULL);
    if (shell_view != NULL) {
        HWND *out_worker = (HWND *)lparam;
        *out_worker = FindWindowExW(NULL, top_hwnd, L"WorkerW", NULL);
    }
    return TRUE;
}

static HWND bp_acquire_workerw(void) {
    HWND progman = FindWindowW(L"Progman", NULL);
    if (!progman) return NULL;

    // Trigger Explorer to spawn the WorkerW behind desktop icons
    DWORD_PTR result = 0;
    SendMessageTimeoutW(progman, 0x052C, 0x0000000D, 0x00000001, SMTO_NORMAL, 1000, &result);

    HWND workerw = NULL;
    EnumWindows(bp_find_workerw_cb, (LPARAM)&workerw);
    if (workerw != NULL) {
        return workerw;
    }

    // Windows 11 24H2+ RaisedDesktop fallback: WorkerW may be a direct child of Progman
    HWND child_worker = FindWindowExW(progman, NULL, L"WorkerW", NULL);
    if (child_worker != NULL) {
        return child_worker;
    }

    return progman;
}

static LRESULT CALLBACK bp_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_DESTROY:
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// ---------------------------------------------------------------------------
// Monitor enumeration
// ---------------------------------------------------------------------------

typedef struct BpEnumCtx {
    BpMonitorInfo *out;
    uint32_t max_count;
    uint32_t count;
} BpEnumCtx;

static BOOL CALLBACK bp_enum_mon_cb(HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM data) {
    (void)hdc;
    (void)rect;
    BpEnumCtx *ctx = (BpEnumCtx *)data;
    if (ctx->count >= ctx->max_count || ctx->count >= BP_MAX_MONITORS) {
        return FALSE;
    }

    MONITORINFOEXW mi;
    ZeroMemory(&mi, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, (LPMONITORINFO)&mi)) {
        return TRUE;
    }

    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    uint32_t hz = 60;
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0) {
        hz = (uint32_t)dm.dmDisplayFrequency;
    }

    g_monitors[ctx->count] = hmon;
    BpMonitorInfo *info = &ctx->out[ctx->count];
    info->index = ctx->count;
    info->x = (int32_t)mi.rcMonitor.left;
    info->y = (int32_t)mi.rcMonitor.top;
    info->width = (int32_t)(mi.rcMonitor.right - mi.rcMonitor.left);
    info->height = (int32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    info->refresh_hz = hz;
    info->is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0;
    ctx->count++;
    return TRUE;
}

// ---------------------------------------------------------------------------
// Public C ABI
// ---------------------------------------------------------------------------

int32_t bp_init(void) {
    if (g_initialized) return 0;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        return -1;
    }

    hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        CoUninitialize();
        return -2;
    }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = bp_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = BP_WND_CLASS;
    RegisterClassExW(&wc);

    g_workerw = bp_acquire_workerw();
    if (!g_workerw) {
        MFShutdown();
        CoUninitialize();
        return -3;
    }

    g_initialized = 1;
    return 0;
}

void bp_shutdown(void) {
    if (!g_initialized) return;
    UnregisterClassW(BP_WND_CLASS, GetModuleHandleW(NULL));
    MFShutdown();
    CoUninitialize();
    g_workerw = NULL;
    g_initialized = 0;
}

uint32_t bp_enum_monitors(BpMonitorInfo *out, uint32_t max_count) {
    if (!out || max_count == 0) return 0;
    BpEnumCtx ctx = { out, max_count, 0 };
    EnumDisplayMonitors(NULL, NULL, bp_enum_mon_cb, (LPARAM)&ctx);
    g_monitor_count = ctx.count;
    return ctx.count;
}

uint64_t bp_create_surface(uint32_t monitor_idx, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!g_initialized || !g_workerw || w <= 0 || h <= 0) return 0;

    BpSurface *s = (BpSurface *)calloc(1, sizeof(BpSurface));
    if (!s) return 0;
    s->monitor_idx = monitor_idx;
    s->width = w;
    s->height = h;

    // Convert virtual desktop coords to WorkerW client coords
    POINT pt = { x, y };
    ScreenToClient(g_workerw, &pt);

    s->hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_NOPARENTNOTIFY,
        BP_WND_CLASS,
        L"BloodPaper",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        pt.x, pt.y, w, h,
        g_workerw,
        NULL,
        GetModuleHandleW(NULL),
        NULL
    );
    if (!s->hwnd) {
        free(s);
        return 0;
    }

    // Create D3D11 hardware device with video decode support
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL out_level;
    HRESULT hr = D3D11CreateDevice(
        NULL,
        D3D_DRIVER_TYPE_HARDWARE,
        NULL,
        flags,
        levels,
        2,
        D3D11_SDK_VERSION,
        &s->d3d_device,
        &out_level,
        &s->d3d_ctx
    );
    if (FAILED(hr)) {
        DestroyWindow(s->hwnd);
        free(s);
        return 0;
    }

    // Enable D3D11 multithread protection required by Media Foundation DXGI manager
    ID3D10Multithread *mt = NULL;
    if (SUCCEEDED(ID3D11Device_QueryInterface(s->d3d_device, &IID_ID3D10Multithread, (void **)&mt))) {
        ID3D10Multithread_SetMultithreadProtected(mt, TRUE);
        ID3D10Multithread_Release(mt);
    }

    // Create DXGI Flip-Discard SwapChain (2 buffers = minimal VRAM)
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    hr = ID3D11Device_QueryInterface(s->d3d_device, &IID_IDXGIDevice, (void **)&dxgi_dev);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory);
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 desc;
        ZeroMemory(&desc, sizeof(desc));
        desc.Width = (UINT)w;
        desc.Height = (UINT)h;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)s->d3d_device, s->hwnd, &desc, NULL, NULL, &s->swapchain);
    }
    if (factory) IDXGIFactory2_Release(factory);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);

    if (FAILED(hr) || !s->swapchain) {
        bp_destroy_surface((uint64_t)(uintptr_t)s);
        return 0;
    }

    hr = IDXGISwapChain1_GetBuffer(s->swapchain, 0, &IID_ID3D11Texture2D, (void **)&s->backbuffer);
    if (FAILED(hr)) {
        bp_destroy_surface((uint64_t)(uintptr_t)s);
        return 0;
    }

    // Bind D3D11 device to Media Foundation DXGI Device Manager (zero-copy HW decode)
    hr = MFCreateDXGIDeviceManager(&s->reset_token, &s->dxgi_mgr);
    if (SUCCEEDED(hr)) {
        hr = IMFDXGIDeviceManager_ResetDevice(s->dxgi_mgr, (IUnknown *)s->d3d_device, s->reset_token);
    }
    if (FAILED(hr)) {
        bp_destroy_surface((uint64_t)(uintptr_t)s);
        return 0;
    }

    return (uint64_t)(uintptr_t)s;
}

void bp_destroy_surface(uint64_t handle) {
    if (handle == 0) return;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;

    if (s->media_engine) {
        IMFMediaEngine_Shutdown(s->media_engine);
        IMFMediaEngine_Release(s->media_engine);
    }
    if (s->notify) {
        IMFMediaEngineNotify_Release((IMFMediaEngineNotify *)s->notify);
    }
    if (s->dxgi_mgr) IMFDXGIDeviceManager_Release(s->dxgi_mgr);
    if (s->backbuffer) ID3D11Texture2D_Release(s->backbuffer);
    if (s->swapchain) IDXGISwapChain1_Release(s->swapchain);
    if (s->d3d_ctx) ID3D11DeviceContext_Release(s->d3d_ctx);
    if (s->d3d_device) ID3D11Device_Release(s->d3d_device);
    if (s->hwnd) DestroyWindow(s->hwnd);
    free(s);
}

int32_t bp_load_video(uint64_t handle, const uint8_t *utf8_path, size_t path_len, uint8_t loop_video, float volume) {
    if (handle == 0 || !utf8_path || path_len == 0) return -1;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;

    if (s->media_engine) {
        IMFMediaEngine_Shutdown(s->media_engine);
        IMFMediaEngine_Release(s->media_engine);
        s->media_engine = NULL;
    }
    if (s->notify) {
        IMFMediaEngineNotify_Release((IMFMediaEngineNotify *)s->notify);
        s->notify = NULL;
    }

    s->notify = bp_notify_create();
    if (!s->notify) return -2;

    IMFMediaEngineClassFactory *factory = NULL;
    IMFAttributes *attrs = NULL;
    HRESULT hr = CoCreateInstance(
        &CLSID_MFMediaEngineClassFactory,
        NULL,
        CLSCTX_INPROC_SERVER,
        &IID_IMFMediaEngineClassFactory,
        (void **)&factory
    );
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attrs, 4);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUnknown(attrs, &MF_MEDIA_ENGINE_CALLBACK, (IUnknown *)s->notify);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUnknown(attrs, &MF_MEDIA_ENGINE_DXGI_MANAGER, (IUnknown *)s->dxgi_mgr);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(attrs, &MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    if (SUCCEEDED(hr)) {
        hr = IMFMediaEngineClassFactory_CreateInstance(
            factory,
            MF_MEDIA_ENGINE_REAL_TIME_MODE,
            attrs,
            &s->media_engine
        );
    }
    if (attrs) IMFAttributes_Release(attrs);
    if (factory) IMFMediaEngineClassFactory_Release(factory);
    if (FAILED(hr) || !s->media_engine) return -3;

    // Convert UTF-8 path to UTF-16 BSTR
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)path_len, NULL, 0);
    if (wlen <= 0) return -4;
    BSTR bstr = SysAllocStringLen(NULL, (UINT)wlen);
    if (!bstr) return -5;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8_path, (int)path_len, bstr, wlen);

    IMFMediaEngine_SetLoop(s->media_engine, loop_video ? TRUE : FALSE);
    IMFMediaEngine_SetVolume(s->media_engine, (double)volume);
    IMFMediaEngine_SetMuted(s->media_engine, volume <= 0.001f ? TRUE : FALSE);
    hr = IMFMediaEngine_SetSource(s->media_engine, bstr);
    SysFreeString(bstr);
    if (FAILED(hr)) return -6;

    s->paused = 0;
    IMFMediaEngine_Play(s->media_engine);
    return 0;
}

int32_t bp_set_paused(uint64_t handle, uint8_t paused) {
    if (handle == 0) return -1;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;
    if (!s->media_engine) return 0;

    if (paused && !s->paused) {
        IMFMediaEngine_Pause(s->media_engine);
        s->paused = 1;
        // Release transient DXGI / D3D11 driver memory immediately when paused
        IDXGIDevice3 *dxgi3 = NULL;
        if (s->d3d_device &&
            SUCCEEDED(ID3D11Device_QueryInterface(s->d3d_device, &IID_IDXGIDevice3, (void **)&dxgi3))) {
            IDXGIDevice3_Trim(dxgi3);
            IDXGIDevice3_Release(dxgi3);
        }
    } else if (!paused && s->paused) {
        IMFMediaEngine_Play(s->media_engine);
        s->paused = 0;
    }
    return 0;
}

int32_t bp_set_volume(uint64_t handle, float volume) {
    if (handle == 0) return -1;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;
    if (!s->media_engine) return 0;
    IMFMediaEngine_SetVolume(s->media_engine, (double)volume);
    IMFMediaEngine_SetMuted(s->media_engine, volume <= 0.001f ? TRUE : FALSE);
    return 0;
}

int32_t bp_set_rate(uint64_t handle, float rate) {
    if (handle == 0) return -1;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;
    if (!s->media_engine) return 0;
    IMFMediaEngine_SetPlaybackRate(s->media_engine, (double)rate);
    return 0;
}

int32_t bp_tick_surface(uint64_t handle) {
    if (handle == 0) return -1;
    BpSurface *s = (BpSurface *)(uintptr_t)handle;

    // Non-blocking Win32 message pump for our child HWND
    MSG msg;
    while (PeekMessageW(&msg, s->hwnd, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (s->paused || !s->media_engine || !s->backbuffer) {
        return 0;
    }

    LONGLONG pts = 0;
    if (IMFMediaEngine_OnVideoStreamTick(s->media_engine, &pts) == S_OK) {
        RECT dst = { 0, 0, s->width, s->height };
        MFARGB border = { 0, 0, 0, 255 };
        HRESULT hr = IMFMediaEngine_TransferVideoFrame(
            s->media_engine,
            (IUnknown *)s->backbuffer,
            NULL,
            &dst,
            &border
        );
        if (SUCCEEDED(hr)) {
            IDXGISwapChain1_Present(s->swapchain, 1, 0);
            return 1; // frame presented
        }
    }
    return 0;
}

int32_t bp_query_power(BpPowerState *out) {
    if (!out) return -1;
    SYSTEM_POWER_STATUS sps;
    if (!GetSystemPowerStatus(&sps)) {
        return -2;
    }
    out->on_battery = (sps.ACLineStatus == 0) ? 1 : 0;
    out->battery_pct = (sps.BatteryLifePercent <= 100) ? sps.BatteryLifePercent : 100;
    out->battery_saver = (sps.SystemStatusFlag != 0) ? 1 : 0;
    out->_pad = 0;
    return 0;
}

static int32_t bp_find_monitor_index(HMONITOR hmon) {
    for (uint32_t i = 0; i < g_monitor_count; i++) {
        if (g_monitors[i] == hmon) return (int32_t)i;
    }
    return 0;
}

int32_t bp_query_foreground(BpForegroundInfo *out, uint8_t *exe_buf, size_t exe_buf_cap) {
    if (!out) return -1;
    ZeroMemory(out, sizeof(*out));
    out->monitor_index = -1;

    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg)) {
        out->is_desktop = 1;
        return 0;
    }

    // Ignore cloaked UWP background windows
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        out->is_desktop = 1;
        return 0;
    }

    // Ignore desktop & taskbar shell windows
    WCHAR cls[64];
    int clen = GetClassNameW(fg, cls, 64);
    if (clen > 0) {
        if (wcscmp(cls, L"Progman") == 0 ||
            wcscmp(cls, L"WorkerW") == 0 ||
            wcscmp(cls, L"Shell_TrayWnd") == 0 ||
            wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
            out->is_desktop = 1;
            return 0;
        }
    }

    HMONITOR hmon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    out->monitor_index = bp_find_monitor_index(hmon);

    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    RECT wr;
    if (GetMonitorInfoW(hmon, &mi) && GetWindowRect(fg, &wr)) {
        if (wr.left <= mi.rcMonitor.left &&
            wr.top <= mi.rcMonitor.top &&
            wr.right >= mi.rcMonitor.right &&
            wr.bottom >= mi.rcMonitor.bottom) {
            out->is_fullscreen = 1;
        }
    }

    WINDOWPLACEMENT wp;
    wp.length = sizeof(wp);
    if (GetWindowPlacement(fg, &wp) && wp.showCmd == SW_SHOWMAXIMIZED) {
        out->is_maximized = 1;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    out->pid = (uint32_t)pid;

    if (pid != 0 && exe_buf && exe_buf_cap > 0) {
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (proc) {
            WCHAR path[MAX_PATH];
            DWORD plen = MAX_PATH;
            if (QueryFullProcessImageNameW(proc, 0, path, &plen)) {
                // Extract lowercase basename only
                const WCHAR *base = path;
                for (DWORD i = 0; i < plen; i++) {
                    if (path[i] == L'\\' || path[i] == L'/') base = &path[i + 1];
                }
                int utf8_len = WideCharToMultiByte(CP_UTF8, 0, base, -1, (char *)exe_buf, (int)exe_buf_cap, NULL, NULL);
                if (utf8_len > 1) {
                    size_t n = (size_t)(utf8_len - 1);
                    for (size_t i = 0; i < n; i++) {
                        if (exe_buf[i] >= 'A' && exe_buf[i] <= 'Z') {
                            exe_buf[i] = (uint8_t)(exe_buf[i] - 'A' + 'a');
                        }
                    }
                    out->exe_name_len = (uint32_t)n;
                }
            }
            CloseHandle(proc);
        }
    }
    return 0;
}

int32_t bp_trim_working_set(void) {
    return SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1) ? 0 : -1;
}

int32_t bp_query_memory(BpMemoryStats *out) {
    if (!out) return -1;
    PROCESS_MEMORY_COUNTERS_EX pmc;
    ZeroMemory(&pmc, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        return -2;
    }
    out->working_set_bytes = (uint64_t)pmc.WorkingSetSize;
    out->private_bytes = (uint64_t)pmc.PrivateUsage;
    return 0;
}

void bp_sleep_ms(uint32_t ms) {
    Sleep(ms);
}

#endif // _WIN32
