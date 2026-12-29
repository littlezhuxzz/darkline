// NAPI module entry (`libentry.so`, nm_modname = "entry") bridging ArkUI
// XComponent + NativeVSync to the Rust cdylib's `rune_ohos_*` C ABI.
#include "ime_bridge.h"

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <arkui/native_gesture.h>
#include <arkui/native_interface.h>
#include <arkui/native_node.h>
#include <arkui/native_node_napi.h>
#include <arkui/ui_input_event.h>
#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>
#include <hilog/log.h>
#include <multimedia/image_framework/image/image_packer_native.h>
#include <multimedia/image_framework/image/image_source_native.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <napi/native_api.h>
#include <native_vsync/native_vsync.h>
#include <native_window/external_window.h>
#include <uv.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// Exact Rust C ABI exported by the Rune OHOS backend crate (cdylib).
extern "C" {
void rune_ohos_set_device_model(const char* utf8, size_t len);
int32_t rune_ohos_start();
int32_t rune_ohos_surface_created(void* window, int32_t width_px, int32_t height_px, double scale);
void rune_ohos_surface_changed(void* window, int32_t width_px, int32_t height_px, double scale);
void rune_ohos_surface_destroyed(void* window);
void rune_ohos_frame(int64_t timestamp_ns);
void rune_ohos_touch(int32_t action, uint64_t pointer_id, float x, float y);
void rune_ohos_touch_ext(int32_t action, uint64_t pointer_id, float x, float y,
                         int64_t time_ns, int32_t tool_type, float pressure,
                         float tilt_x, float tilt_y);
void rune_ohos_pen_hover(uint64_t pointer_id, float x, float y, float tilt_x, float tilt_y);
void rune_ohos_ime_commit_text(const char* utf8, size_t len);
void rune_ohos_ime_composing_text(const char* utf8, size_t len);
void rune_ohos_ime_delete(int32_t before_chars, int32_t after_chars);
void rune_ohos_ime_finish();
void rune_ohos_ime_cancel();
void rune_ohos_set_app_dirs(const char* config_dir, const char* data_dir, const char* cache_dir);
int64_t rune_ohos_next_frame_delay_ms();
void rune_ohos_set_keyboard_inset(float points_vp);
void rune_ohos_set_wake_callback(uintptr_t cb);
void rune_ohos_set_dark_mode(int32_t dark);
void rune_ohos_mouse(int32_t action, int32_t button, float x, float y);
void rune_ohos_axis(float x, float y, float dx, float dy, float pinch_scale, int32_t phase);
void rune_ohos_wheel(float x, float y, float dx, float dy, float ticks_x, float ticks_y,
                     int32_t phase, uint32_t flags, uint32_t mods_mask);
int32_t rune_ohos_cursor();
void rune_ohos_key(int32_t action, int32_t key_code, uint32_t mods_mask, const char* utf8, size_t utf8_len);
void rune_ohos_open_file(const char* path_utf8, size_t len);
int32_t rune_ohos_poll_file_dialog(uint64_t* out_id, int32_t* out_kind, int32_t* out_multiple,
                                   uint8_t* name_buf, size_t name_cap, size_t* name_len,
                                   uint8_t* filters_buf, size_t filters_cap, size_t* filters_len);
void rune_ohos_answer_file_dialog(uint64_t id, int32_t cancelled, const char* paths_utf8, size_t paths_len);
void rune_ohos_set_clipboard_callbacks(uintptr_t set_cb, uintptr_t get_cb);
void rune_ohos_set_clipboard_image_callbacks(uintptr_t set_img_cb, uintptr_t get_img_cb);
void rune_ohos_set_ocr_callback(uintptr_t cb);
int32_t rune_ohos_poll_open_url(uint8_t* buf, size_t cap, size_t* out_len);
int32_t rune_ohos_poll_open_path(int32_t* out_action, uint8_t* buf, size_t cap, size_t* out_len);
void rune_ohos_drop_hover(int32_t over, float x, float y);
void rune_ohos_drop_files(const char* paths_utf8, size_t len, float x, float y);
int32_t rune_ohos_poll_window_title(uint8_t* buf, size_t cap, size_t* out_len);
int32_t rune_ohos_poll_window_cmd(int32_t* out_cmd, int32_t* out_arg);
void rune_ohos_set_window_state(int32_t full_screen, int32_t maximized);
int32_t rune_ohos_request_close();
int32_t rune_ohos_poll_print(uint64_t* out_id,
                             uint8_t* path_buf, size_t path_cap, size_t* path_len,
                             uint8_t* title_buf, size_t title_cap, size_t* title_len);
void rune_ohos_finish_print(uint64_t id, int32_t status, const char* err_utf8, size_t err_len);
void rune_ohos_set_focus(int32_t focused);
void rune_ohos_on_background();
void rune_ohos_shutdown();
}

namespace {

std::mutex g_clipboardMutex;
std::string g_lastClipboardText;
std::vector<uint8_t> g_lastClipboardPng;

int32_t ClipboardSetImageCB(const uint8_t* png, size_t len) {
    if (png == nullptr || len == 0) {
        return 0;
    }
    std::vector<uint8_t> copy(png, png + len);
    {
        std::lock_guard<std::mutex> lock(g_clipboardMutex);
        g_lastClipboardPng = copy;
    }
    bool wrote = false;
    OH_ImageSourceNative* src = nullptr;
    OH_DecodingOptions* decOpts = nullptr;
    OH_PixelmapNative* pm = nullptr;
    if (OH_ImageSourceNative_CreateFromData(copy.data(), copy.size(), &src) == IMAGE_SUCCESS && src != nullptr) {
        if (OH_DecodingOptions_Create(&decOpts) == IMAGE_SUCCESS && decOpts != nullptr) {
            if (OH_ImageSourceNative_CreatePixelmap(src, decOpts, &pm) == IMAGE_SUCCESS && pm != nullptr) {
                OH_Pasteboard* pb = OH_Pasteboard_Create();
                OH_UdsPixelMap* udsPm = OH_UdsPixelMap_Create();
                OH_UdmfRecord* rec = OH_UdmfRecord_Create();
                OH_UdmfData* data = OH_UdmfData_Create();
                if (pb != nullptr && udsPm != nullptr && rec != nullptr && data != nullptr) {
                    if (OH_UdsPixelMap_SetPixelMap(udsPm, pm) == 0 &&
                        OH_UdmfRecord_AddPixelMap(rec, udsPm) == 0 &&
                        OH_UdmfData_AddRecord(data, rec) == 0 &&
                        OH_Pasteboard_SetData(pb, data) == 0) {
                        wrote = true;
                    }
                }
                if (data != nullptr) { OH_UdmfData_Destroy(data); }
                if (rec != nullptr) { OH_UdmfRecord_Destroy(rec); }
                if (udsPm != nullptr) { OH_UdsPixelMap_Destroy(udsPm); }
                if (pb != nullptr) { OH_Pasteboard_Destroy(pb); }
            }
        }
    }
    if (pm != nullptr) { OH_PixelmapNative_Release(pm); }
    if (decOpts != nullptr) { OH_DecodingOptions_Release(decOpts); }
    if (src != nullptr) { OH_ImageSourceNative_Release(src); }
    return wrote ? 1 : 1;
}

void ClipboardGetImageCB(void* ctx, void (*on_data)(void*, const uint8_t*, size_t)) {
    if (ctx == nullptr || on_data == nullptr) {
        return;
    }
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb != nullptr) {
        int status = -1;
        OH_UdmfData* data = OH_Pasteboard_GetData(pb, &status);
        if (data != nullptr && status == 0) {
            unsigned int recCount = 0;
            OH_UdmfRecord** recs = OH_UdmfData_GetRecords(data, &recCount);
            for (unsigned int i = 0; recs != nullptr && i < recCount; ++i) {
                if (recs[i] == nullptr) {
                    continue;
                }
                unsigned int typeCount = 0;
                char** types = OH_UdmfRecord_GetTypes(recs[i], &typeCount);
                bool hasImage = false;
                for (unsigned int t = 0; types != nullptr && t < typeCount; ++t) {
                    if (types[t] != nullptr &&
                        (std::strcmp(types[t], "openharmony.pixel-map") == 0 ||
                         std::strcmp(types[t], "openharmony.pixelMap") == 0 ||
                         std::strcmp(types[t], "general.image") == 0)) {
                        hasImage = true;
                        break;
                    }
                }
                if (!hasImage) {
                    continue;
                }
                OH_UdsPixelMap* udsPm = OH_UdsPixelMap_Create();
                OH_Pixelmap_InitializationOptions* initOpts = nullptr;
                OH_PixelmapNative* pm = nullptr;
                if (udsPm != nullptr &&
                    OH_UdmfRecord_GetPixelMap(recs[i], udsPm) == 0 &&
                    OH_PixelmapInitializationOptions_Create(&initOpts) == IMAGE_SUCCESS &&
                    initOpts != nullptr) {
                    OH_PixelmapInitializationOptions_SetWidth(initOpts, 1);
                    OH_PixelmapInitializationOptions_SetHeight(initOpts, 1);
                    OH_PixelmapInitializationOptions_SetPixelFormat(initOpts, PIXEL_FORMAT_RGBA_8888);
                    if (OH_PixelmapNative_CreateEmptyPixelmap(initOpts, &pm) == IMAGE_SUCCESS && pm != nullptr) {
                        OH_UdsPixelMap_GetPixelMap(udsPm, pm);
                        OH_ImagePackerNative* packer = nullptr;
                        OH_PackingOptions* packOpts = nullptr;
                        if (OH_ImagePackerNative_Create(&packer) == IMAGE_SUCCESS && packer != nullptr &&
                            OH_PackingOptions_Create(&packOpts) == IMAGE_SUCCESS && packOpts != nullptr) {
                            char mime[] = "image/png";
                            Image_MimeType fmt{};
                            fmt.data = mime;
                            fmt.size = std::strlen(mime);
                            OH_PackingOptions_SetMimeType(packOpts, &fmt);
                            size_t outSize = 4u * 1024u * 1024u;
                            std::vector<uint8_t> out(outSize);
                            Image_ErrorCode prc = OH_ImagePackerNative_PackToDataFromPixelmap(
                                packer, packOpts, pm, out.data(), &outSize);
                            if (prc == IMAGE_SUCCESS && outSize > 0) {
                                on_data(ctx, out.data(), outSize);
                                OH_PackingOptions_Release(packOpts);
                                OH_ImagePackerNative_Release(packer);
                                OH_PixelmapNative_Release(pm);
                                OH_PixelmapInitializationOptions_Release(initOpts);
                                OH_UdsPixelMap_Destroy(udsPm);
                                OH_UdmfData_Destroy(data);
                                OH_Pasteboard_Destroy(pb);
                                return;
                            }
                        }
                        if (packOpts != nullptr) { OH_PackingOptions_Release(packOpts); }
                        if (packer != nullptr) { OH_ImagePackerNative_Release(packer); }
                    }
                }
                if (pm != nullptr) { OH_PixelmapNative_Release(pm); }
                if (initOpts != nullptr) { OH_PixelmapInitializationOptions_Release(initOpts); }
                if (udsPm != nullptr) { OH_UdsPixelMap_Destroy(udsPm); }
            }
            OH_UdmfData_Destroy(data);
        }
        OH_Pasteboard_Destroy(pb);
    }
    std::vector<uint8_t> fallback;
    {
        std::lock_guard<std::mutex> lock(g_clipboardMutex);
        fallback = g_lastClipboardPng;
    }
    if (!fallback.empty()) {
        on_data(ctx, fallback.data(), fallback.size());
    }
}

struct OcrJob {
    uint64_t id = 0;
    std::vector<uint8_t> rgba;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t detectDirection = 0;
    bool done = false;
    bool ok = false;
    std::string payload;
    std::mutex mu;
    std::condition_variable cv;
};

std::mutex g_ocrMutex;
napi_threadsafe_function g_ocrTsfn = nullptr;
std::unordered_map<uint64_t, std::shared_ptr<OcrJob>> g_ocrJobs;
uint64_t g_nextOcrJobId = 1;
bool g_ocrShuttingDown = false;

void AbortPendingOcrJobs() {
    std::vector<std::shared_ptr<OcrJob>> pending;
    {
        std::lock_guard<std::mutex> lock(g_ocrMutex);
        g_ocrShuttingDown = true;
        for (auto& kv : g_ocrJobs) {
            pending.push_back(kv.second);
        }
        g_ocrJobs.clear();
    }
    for (auto& job : pending) {
        std::lock_guard<std::mutex> lk(job->mu);
        job->done = true;
        job->ok = false;
        job->payload = "shutting down";
        job->cv.notify_all();
    }
}

void CallOcrJs(napi_env env, napi_value jsCb, void* /*context*/, void* data) {
    auto* holder = static_cast<std::shared_ptr<OcrJob>*>(data);
    if (holder == nullptr) {
        return;
    }
    std::shared_ptr<OcrJob> job = std::move(*holder);
    delete holder;
    if (env == nullptr || jsCb == nullptr || !job) {
        return;
    }
    void* bufData = nullptr;
    napi_value arrayBuf = nullptr;
    if (napi_create_arraybuffer(env, job->rgba.size(), &bufData, &arrayBuf) != napi_ok ||
        bufData == nullptr || arrayBuf == nullptr) {
        std::lock_guard<std::mutex> lk(job->mu);
        job->done = true;
        job->ok = false;
        job->payload = "failed to allocate OCR ArrayBuffer";
        job->cv.notify_all();
        return;
    }
    if (!job->rgba.empty()) {
        std::memcpy(bufData, job->rgba.data(), job->rgba.size());
    }
    napi_value argv[5] = {nullptr, arrayBuf, nullptr, nullptr, nullptr};
    napi_create_double(env, static_cast<double>(job->id), &argv[0]);
    napi_create_uint32(env, job->width, &argv[2]);
    napi_create_uint32(env, job->height, &argv[3]);
    napi_get_boolean(env, job->detectDirection != 0, &argv[4]);
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    napi_status st = napi_call_function(env, undef, jsCb, 5, argv, nullptr);
    if (st != napi_ok) {
        std::lock_guard<std::mutex> lk(job->mu);
        job->done = true;
        job->ok = false;
        job->payload = "failed to invoke ArkTS OCR handler";
        job->cv.notify_all();
    }
}

void OhosOcrCB(const uint8_t* rgba, size_t rgbaLen, uint32_t width, uint32_t height,
               int32_t detectDirection, void* ctx,
               void (*onDone)(void* ctx, int32_t ok, const uint8_t* data, size_t len)) {
    if (onDone == nullptr) {
        return;
    }
    if (rgba == nullptr || rgbaLen == 0 || width == 0 || height == 0) {
        const char msg[] = "empty OCR image";
        onDone(ctx, 0, reinterpret_cast<const uint8_t*>(msg), sizeof(msg) - 1);
        return;
    }
    auto job = std::make_shared<OcrJob>();
    job->rgba.assign(rgba, rgba + rgbaLen);
    job->width = width;
    job->height = height;
    job->detectDirection = detectDirection;

    napi_threadsafe_function tsfn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ocrMutex);
        if (g_ocrShuttingDown || g_ocrTsfn == nullptr) {
            const char msg[] = "CoreVisionKit OCR handler not registered";
            onDone(ctx, 0, reinterpret_cast<const uint8_t*>(msg), sizeof(msg) - 1);
            return;
        }
        job->id = g_nextOcrJobId++;
        g_ocrJobs[job->id] = job;
        tsfn = g_ocrTsfn;
        napi_acquire_threadsafe_function(tsfn);
    }

    auto* holder = new std::shared_ptr<OcrJob>(job);
    napi_status st = napi_call_threadsafe_function(tsfn, holder, napi_tsfn_nonblocking);
    napi_release_threadsafe_function(tsfn, napi_tsfn_release);
    if (st != napi_ok) {
        delete holder;
        {
            std::lock_guard<std::mutex> lock(g_ocrMutex);
            g_ocrJobs.erase(job->id);
        }
        const char msg[] = "failed to schedule OCR job";
        onDone(ctx, 0, reinterpret_cast<const uint8_t*>(msg), sizeof(msg) - 1);
        return;
    }

    bool finished = false;
    {
        std::unique_lock<std::mutex> lk(job->mu);
        finished = job->cv.wait_for(lk, std::chrono::seconds(30), [&job]() { return job->done; });
    }
    {
        std::lock_guard<std::mutex> lock(g_ocrMutex);
        g_ocrJobs.erase(job->id);
    }
    if (!finished) {
        const char msg[] = "CoreVisionKit OCR timed out";
        onDone(ctx, 0, reinterpret_cast<const uint8_t*>(msg), sizeof(msg) - 1);
        return;
    }
    onDone(ctx, job->ok ? 1 : 0,
           reinterpret_cast<const uint8_t*>(job->payload.data()), job->payload.size());
}

void ClipboardSetCB(const uint8_t* utf8, size_t len) {
    std::string copy;
    if (utf8 != nullptr && len > 0) {
        copy.assign(reinterpret_cast<const char*>(utf8), len);
    }
    {
        std::lock_guard<std::mutex> lock(g_clipboardMutex);
        g_lastClipboardText = copy;
    }
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb == nullptr) {
        return;
    }
    OH_UdsPlainText* plain = OH_UdsPlainText_Create();
    OH_UdmfRecord* rec = OH_UdmfRecord_Create();
    OH_UdmfData* data = OH_UdmfData_Create();
    if (plain != nullptr && rec != nullptr && data != nullptr) {
        OH_UdsPlainText_SetContent(plain, copy.c_str());
        if (OH_UdmfRecord_AddPlainText(rec, plain) == 0 && OH_UdmfData_AddRecord(data, rec) == 0) {
            OH_Pasteboard_SetData(pb, data);
        }
    }
    if (data != nullptr) { OH_UdmfData_Destroy(data); }
    if (rec != nullptr) { OH_UdmfRecord_Destroy(rec); }
    if (plain != nullptr) { OH_UdsPlainText_Destroy(plain); }
    OH_Pasteboard_Destroy(pb);
}

ptrdiff_t ClipboardReadFallback(uint8_t* buf, size_t cap) {
    std::lock_guard<std::mutex> lock(g_clipboardMutex);
    if (g_lastClipboardText.empty()) {
        return -1;
    }
    size_t n = g_lastClipboardText.size() < cap ? g_lastClipboardText.size() : cap;
    std::memcpy(buf, g_lastClipboardText.data(), n);
    return static_cast<ptrdiff_t>(n);
}

ptrdiff_t ClipboardGetCB(uint8_t* buf, size_t cap) {
    if (buf == nullptr || cap == 0) {
        return -1;
    }
    OH_Pasteboard* pb = OH_Pasteboard_Create();
    if (pb != nullptr) {
        int status = -1;
        OH_UdmfData* data = OH_Pasteboard_GetData(pb, &status);
        if (data != nullptr && status == 0) {
            OH_UdsPlainText* plain = OH_UdsPlainText_Create();
            if (plain != nullptr && OH_UdmfData_GetPrimaryPlainText(data, plain) == 0) {
                const char* content = OH_UdsPlainText_GetContent(plain);
                if (content != nullptr) {
                    size_t len = std::strlen(content);
                    size_t n = len < cap ? len : cap;
                    std::memcpy(buf, content, n);
                    OH_UdsPlainText_Destroy(plain);
                    OH_UdmfData_Destroy(data);
                    OH_Pasteboard_Destroy(pb);
                    return static_cast<ptrdiff_t>(n);
                }
            }
            if (plain != nullptr) { OH_UdsPlainText_Destroy(plain); }
            OH_UdmfData_Destroy(data);
        }
        OH_Pasteboard_Destroy(pb);
    }
    return ClipboardReadFallback(buf, cap);
}

} // namespace

namespace {

constexpr unsigned int kLogDomain = 0xFF00;
constexpr const char* kLogTag = "RuneNapi";
constexpr const char* kVsyncName = "RuneVSync";

#ifndef OH_NATIVE_XCOMPONENT_OBJ
#define OH_NATIVE_XCOMPONENT_OBJ "__NATIVE_XCOMPONENT_OBJ__"
#endif

std::mutex g_mutex;
OH_NativeXComponent* g_component = nullptr;
void* g_window = nullptr;
int32_t g_widthPx = 0;
int32_t g_heightPx = 0;
double g_scale = 1.0;
bool g_started = false;
bool g_surfaceAlive = false;

OH_NativeVSync* g_vsync = nullptr;
std::atomic<bool> g_vsyncPending{false};
std::atomic<bool> g_foreground{true};
// Once native DispatchTouchEvent has fired, ignore ArkTS `onTouch` duplicates.
std::atomic<bool> g_nativeTouchActive{false};
// Once native NODE_ON_AXIS has fired on the XComponent, ignore ArkTS `onAxisEvent` duplicates.
std::atomic<bool> g_nativeAxisActive{false};
double g_lastNativePinchRatio = 0.0;
float g_lastPointerX = 0.0f;
float g_lastPointerY = 0.0f;
std::atomic<int> g_axisLogCount{0};
std::atomic<int> g_coastLogCount{0};
std::atomic<int> g_touchLogCount{0};
std::atomic<int> g_pinchLogCount{0};
bool g_pinchGestureActive = false;
bool g_suppressTouchForPinch = false;
float g_lastTouchPinchScale = 1.0f;
float g_lastTouchPinchX = 0.0f;
float g_lastTouchPinchY = 0.0f;
std::atomic<uint32_t> g_lastModsMask{0};

int32_t EnsureStartedLocked() {
    if (g_started) {
        return 0;
    }
    int32_t rc = rune_ohos_start();
    if (rc == 0) {
        g_started = true;
    } else {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "rune_ohos_start failed: %{public}d", rc);
    }
    return rc;
}

double ScaleLocked() {
    return g_scale > 0.0 ? g_scale : 1.0;
}

void ReadSurfaceSizeLocked(OH_NativeXComponent* component, void* window, int32_t* w, int32_t* h) {
    uint64_t width = 0;
    uint64_t height = 0;
    if (component != nullptr &&
        OH_NativeXComponent_GetXComponentSize(component, window, &width, &height) ==
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
        width > 0 && height > 0) {
        *w = static_cast<int32_t>(width);
        *h = static_cast<int32_t>(height);
    }
}

bool CanRenderLocked() {
    return g_surfaceAlive && g_window != nullptr && g_foreground.load();
}

void RequestVSyncIfNeeded();

uv_async_t g_frameAsync;
bool g_frameAsyncInited = false;
std::atomic<long long> g_pendingFrameTs{0};
uv_async_t g_wakeAsync;
bool g_wakeAsyncInited = false;
uv_timer_t g_frameTimer;
bool g_frameTimerInited = false;
std::atomic<bool> g_frameNeeded{true};
std::atomic<double> g_originXvp{0.0};
std::atomic<double> g_originYvp{0.0};
void RequestVSyncIfNeeded();
void ScheduleNextFrame();

void PumpFrameOnUi(int64_t tsNs) {
    if (g_frameTimerInited) {
        uv_timer_stop(&g_frameTimer);
    }
    g_frameNeeded.store(false);
    double scale = 1.0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!CanRenderLocked()) {
            g_frameNeeded.store(true);
            return;
        }
        scale = g_scale > 0.0 ? g_scale : 1.0;
        rune_ohos_frame(tsNs);
    }
    RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
    ScheduleNextFrame();
}

void OnFrameTimer(uv_timer_t* handle) {
    (void)handle;
    g_frameNeeded.store(true);
    PumpFrameOnUi(0);
}

// Runs on the ArkUI UI thread's libuv loop (vsync tick or explicit touch pump).
void OnMainFrameAsync(uv_async_t* handle) {
    (void)handle;
    PumpFrameOnUi(g_pendingFrameTs.load());
}

// Runtime waker delivery (timers, async state changes): coalesce onto the next vsync tick
// so rapid input/animation bursts never stall the UI thread on synchronous swapchain presents.
void OnWakeAsync(uv_async_t* handle) {
    (void)handle;
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

// Registered with Rust `RuntimeCore` waker: may be called on ANY thread (or re-entrantly from
// inside a frame while holding g_mutex), so only set an atomic and post a libuv async handle.
void OnRustWakeCallback() {
    g_frameNeeded.store(true);
    if (g_wakeAsyncInited) {
        uv_async_send(&g_wakeAsync);
    }
}

void OnVSyncCB(long long timestampNs, void* data) {
    (void)data;
    g_vsyncPending.store(false);
    // OH_NativeVSync delivers callbacks on a private vsync thread; marshal to the
    // main thread so Rust's thread-local host state and Runtime are used safely.
    if (g_frameAsyncInited) {
        g_pendingFrameTs.store(static_cast<long long>(timestampNs));
        uv_async_send(&g_frameAsync);
    }
}

// Must NOT be called while holding g_mutex: RequestFrame may wake the vsync
// thread immediately. `g_vsyncPending` deduplicates outstanding requests.
void RequestVSyncIfNeeded() {
    bool canRender = false;
    bool hasVsync = false;
    bool shouldSchedule = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        canRender = CanRenderLocked();
        hasVsync = (g_vsync != nullptr);
        shouldSchedule = canRender && hasVsync && !g_vsyncPending.load();
        if (shouldSchedule) {
            g_vsyncPending.store(true);
        }
    }
    if (shouldSchedule) {
        int rc = OH_NativeVSync_RequestFrame(g_vsync, OnVSyncCB, nullptr);
        if (rc != 0) {
            g_vsyncPending.store(false);
            OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "RequestFrame failed: %{public}d", rc);
            hasVsync = false;
        }
    }
    if (canRender && !hasVsync) {
        static thread_local bool inFallback = false;
        if (!inFallback) {
            inFallback = true;
            PumpFrameOnUi(0);
            inFallback = false;
        }
    }
}

// Demand-driven frame scheduling (UI thread only, never holding g_mutex).
void ScheduleNextFrame() {
    if (!g_foreground.load()) {
        return;
    }
    int64_t delayMs = -1;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!CanRenderLocked()) {
            return;
        }
        delayMs = rune_ohos_next_frame_delay_ms();
    }
    if (delayMs == 0 || g_frameNeeded.load()) {
        RequestVSyncIfNeeded();
    } else if (delayMs > 0 && g_frameTimerInited) {
        uv_timer_start(&g_frameTimer, OnFrameTimer, static_cast<uint64_t>(delayMs), 0);
    }
}

// Per-finger press state machine (bounded, allocation-free). Callers hold g_mutex.
uint64_t g_downFingerIds[32] = {};
size_t g_downFingerCount = 0;

int FindDownFingerLocked(uint64_t id) {
    for (size_t i = 0; i < g_downFingerCount; ++i) {
        if (g_downFingerIds[i] == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Filters duplicate `Down` (finger already down) and orphan `Move`/`Up`/`Cancel`
// (finger not down) so duplicated or malformed bridge events cannot synthesize
// extra presses.
bool DispatchTouchExtFilteredLocked(int32_t action, uint64_t pointerId, float x, float y,
                                    int64_t timeNs, int32_t toolType, float pressure,
                                    float tiltX, float tiltY) {
    if (!g_surfaceAlive) {
        return false;
    }
    int slot = FindDownFingerLocked(pointerId);
    switch (action) {
        case 0: // Down
            if (slot >= 0 || g_downFingerCount >= 32) {
                return false;
            }
            g_downFingerIds[g_downFingerCount++] = pointerId;
            rune_ohos_touch_ext(0, pointerId, x, y, timeNs, toolType, pressure, tiltX, tiltY);
            return true;
        case 2: // Move
            if (slot < 0) {
                return false;
            }
            rune_ohos_touch_ext(2, pointerId, x, y, timeNs, toolType, pressure, tiltX, tiltY);
            return true;
        case 1: // Up
        case 3: // Cancel
            if (slot < 0) {
                return false;
            }
            g_downFingerIds[slot] = g_downFingerIds[--g_downFingerCount];
            rune_ohos_touch_ext(action, pointerId, x, y, timeNs, toolType, pressure, tiltX, tiltY);
            return true;
        default:
            return false;
    }
}

bool DispatchTouchFilteredLocked(int32_t action, uint64_t pointerId, float x, float y) {
    if (!g_surfaceAlive) {
        return false;
    }
    int slot = FindDownFingerLocked(pointerId);
    switch (action) {
        case 0: // Down
            if (slot >= 0 || g_downFingerCount >= 32) {
                return false;
            }
            g_downFingerIds[g_downFingerCount++] = pointerId;
            rune_ohos_touch(0, pointerId, x, y);
            return true;
        case 2: // Move
            if (slot < 0) {
                return false;
            }
            rune_ohos_touch(2, pointerId, x, y);
            return true;
        case 1: // Up
        case 3: // Cancel
            if (slot < 0) {
                return false;
            }
            g_downFingerIds[slot] = g_downFingerIds[--g_downFingerCount];
            rune_ohos_touch(action, pointerId, x, y);
            return true;
        default:
            return false;
    }
}

// Sends Cancel for fingers still down and clears state. Callers hold g_mutex.
void CancelActiveFingersLocked() {
    if (g_downFingerCount == 0) {
        return;
    }
    if (g_surfaceAlive) {
        for (size_t i = 0; i < g_downFingerCount; ++i) {
            rune_ohos_touch(3, g_downFingerIds[i], 0.0f, 0.0f);
        }
    }
    g_downFingerCount = 0;
}

void MapTouchEvent(OH_NativeXComponent* component, void* window) {
    OH_NativeXComponent_TouchEvent touchEvent{};
    if (OH_NativeXComponent_GetTouchEvent(component, window, &touchEvent) !=
        OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        return;
    }
    int32_t action = -1;
    switch (touchEvent.type) {
        case OH_NATIVEXCOMPONENT_DOWN:
            action = 0;
            break;
        case OH_NATIVEXCOMPONENT_UP:
            action = 1;
            break;
        case OH_NATIVEXCOMPONENT_MOVE:
            action = 2;
            break;
        case OH_NATIVEXCOMPONENT_CANCEL:
            action = 3;
            break;
        default:
            return;
    }

    bool dispatched = false;
    double scale = 1.0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        scale = ScaleLocked();
        // touchEvent.x/y are physical px relative to the XComponent top-left.
        // `touchEvent.id` / `x` / `y` describe the finger that triggered this event.
        dispatched = DispatchTouchFilteredLocked(action, static_cast<uint64_t>(touchEvent.id),
                                                 static_cast<float>(touchEvent.x / scale),
                                                 static_cast<float>(touchEvent.y / scale));
    }
    if (dispatched) {
        // Native DispatchTouchEvent suppresses ArkTS touch, so it must drive frame scheduling too.
        g_frameNeeded.store(true);
        if (action == 0 || action == 1) {
            PumpFrameOnUi(0);
        } else {
            RequestVSyncIfNeeded();
        }
        RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
    }
}

void OnSurfaceCreatedCB(OH_NativeXComponent* component, void* window) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        int32_t w = g_widthPx;
        int32_t h = g_heightPx;
        ReadSurfaceSizeLocked(component, window, &w, &h);
        g_component = component;
        g_window = window;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        g_surfaceAlive = true;
        int32_t rc = rune_ohos_surface_created(window, w, h, scale);
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "SurfaceCreated: %{public}dx%{public}d scale=%{public}.3f rc=%{public}d",
                     w, h, scale, rc);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnSurfaceChangedCB(OH_NativeXComponent* component, void* window) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* target = window != nullptr ? window : g_window;
        int32_t w = g_widthPx;
        int32_t h = g_heightPx;
        ReadSurfaceSizeLocked(component, target, &w, &h);
        g_component = component;
        g_window = target;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        if (g_surfaceAlive) {
            rune_ohos_surface_changed(target, w, h, scale);
        } else {
            g_surfaceAlive = true;
            rune_ohos_surface_created(target, w, h, scale);
        }
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "SurfaceChanged: %{public}dx%{public}d scale=%{public}.3f", w, h, scale);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnSurfaceDestroyedCB(OH_NativeXComponent* component, void* window) {
    (void)component;
    std::lock_guard<std::mutex> lock(g_mutex);
    void* target = g_window != nullptr ? g_window : window;
    CancelActiveFingersLocked();
    if (g_surfaceAlive && target != nullptr) {
        rune_ohos_surface_destroyed(target);
    }
    g_surfaceAlive = false;
    g_window = nullptr;
    g_widthPx = 0;
    g_heightPx = 0;
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "SurfaceDestroyed");
}

void DispatchTouchEventCB(OH_NativeXComponent* component, void* window) {
    g_nativeTouchActive.store(true);
    MapTouchEvent(component, window);
}

OH_NativeXComponent_Callback MakeXComponentCallback() {
    OH_NativeXComponent_Callback cb{};
    cb.OnSurfaceCreated = OnSurfaceCreatedCB;
    cb.OnSurfaceChanged = OnSurfaceChangedCB;
    cb.OnSurfaceDestroyed = OnSurfaceDestroyedCB;
    cb.DispatchTouchEvent = DispatchTouchEventCB;
    return cb;
}

OH_NativeXComponent_Callback g_xcomponentCallback = MakeXComponentCallback();

bool ReadStringArg(napi_env env, napi_value value, std::string& out) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok) {
        return false;
    }
    std::string buf(len + 1, '\0');
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, value, buf.data(), len + 1, &copied) != napi_ok) {
        return false;
    }
    buf.resize(copied);
    out = std::move(buf);
    return true;
}

napi_value MakeUndefined(napi_env env) {
    napi_value undef = nullptr;
    napi_get_undefined(env, &undef);
    return undef;
}

napi_value NapiStart(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t rc;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rc = EnsureStartedLocked();
    }
    RequestVSyncIfNeeded();
    napi_value out = nullptr;
    napi_create_int32(env, rc, &out);
    return out;
}

napi_value NapiSetDensity(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double density = 1.0;
        if (napi_get_value_double(env, args[0], &density) == napi_ok && std::isfinite(density) && density > 0.0) {
            std::lock_guard<std::mutex> lock(g_mutex);
            double oldScale = g_scale;
            g_scale = density;
            // If surface already exists and density changed, refresh Rust logical size.
            if (g_surfaceAlive && g_window != nullptr && std::fabs(oldScale - density) > 1e-6) {
                rune_ohos_surface_changed(g_window, g_widthPx, g_heightPx, density);
            }
        }
    }
    return MakeUndefined(env);
}

napi_value NapiOnBackground(napi_env env, napi_callback_info info) {
    (void)info;
    RuneImeBridge_HideAndDetach();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        g_pinchGestureActive = false;
        g_suppressTouchForPinch = false;
        g_lastTouchPinchScale = 1.0f;
        rune_ohos_on_background();
        g_foreground.store(false);
        g_vsyncPending.store(false);
    }
    if (g_frameTimerInited) {
        uv_timer_stop(&g_frameTimer);
    }
    return MakeUndefined(env);
}

napi_value NapiShutdown(napi_env env, napi_callback_info info) {
    (void)info;
    AbortPendingOcrJobs();
    RuneImeBridge_HideAndDetach();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        g_pinchGestureActive = false;
        g_suppressTouchForPinch = false;
        g_lastTouchPinchScale = 1.0f;
        rune_ohos_shutdown();
        g_surfaceAlive = false;
        g_window = nullptr;
        g_widthPx = 0;
        g_heightPx = 0;
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchMouse(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = -1;
        int32_t button = 0;
        double x = 0.0;
        double y = 0.0;
        napi_get_value_int32(env, args[0], &action);
        napi_get_value_int32(env, args[1], &button);
        napi_get_value_double(env, args[2], &x);
        napi_get_value_double(env, args[3], &y);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_lastPointerX = static_cast<float>(x);
            g_lastPointerY = static_cast<float>(y);
            rune_ohos_mouse(action, button, static_cast<float>(x), static_cast<float>(y));
        }
        g_frameNeeded.store(true);
        if (action == 0 || action == 1) {
            PumpFrameOnUi(0);
        } else {
            RequestVSyncIfNeeded();
        }
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchAxis(napi_env env, napi_callback_info info) {
    if (g_nativeAxisActive.load()) {
        return MakeUndefined(env);
    }
    size_t argc = 6;
    napi_value args[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 6) {
        double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0, pinch = 0.0;
        int32_t phase = 1;
        napi_get_value_double(env, args[0], &x);
        napi_get_value_double(env, args[1], &y);
        napi_get_value_double(env, args[2], &dx);
        napi_get_value_double(env, args[3], &dy);
        napi_get_value_double(env, args[4], &pinch);
        napi_get_value_int32(env, args[5], &phase);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_axis(static_cast<float>(x), static_cast<float>(y),
                           static_cast<float>(dx), static_cast<float>(dy),
                           static_cast<float>(pinch), phase);
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchKey(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = 0;
        int32_t keyCode = 0;
        uint32_t modsMask = 0;
        std::string text;
        napi_get_value_int32(env, args[0], &action);
        napi_get_value_int32(env, args[1], &keyCode);
        napi_get_value_uint32(env, args[2], &modsMask);
        g_lastModsMask.store(modsMask);
        ReadStringArg(env, args[3], text);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_key(action, keyCode, modsMask, text.data(), text.size());
        }
        g_frameNeeded.store(true);
        PumpFrameOnUi(0);
    }
    return MakeUndefined(env);
}

napi_value NapiSetFocus(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool focused = false;
    if (argc >= 1 && napi_get_value_bool(env, args[0], &focused) == napi_ok) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_focus(focused ? 1 : 0);
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiOpenFile(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string path;
    if (argc >= 1 && ReadStringArg(env, args[0], path) && !path.empty()) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_open_file(path.data(), path.size());
        }
        g_frameNeeded.store(true);
        PumpFrameOnUi(0);
    }
    return MakeUndefined(env);
}

napi_value NapiAnswerFileDialog(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        double idVal = 0.0;
        bool cancelled = true;
        std::string paths;
        napi_get_value_double(env, args[0], &idVal);
        napi_get_value_bool(env, args[1], &cancelled);
        ReadStringArg(env, args[2], paths);
        uint64_t id = idVal > 0.0 ? static_cast<uint64_t>(idVal) : 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_answer_file_dialog(id, cancelled ? 1 : 0, paths.data(), paths.size());
        }
        g_frameNeeded.store(true);
        PumpFrameOnUi(0);
    }
    return MakeUndefined(env);
}

napi_value NapiGetCursor(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t code = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        code = rune_ohos_cursor();
    }
    napi_value out = nullptr;
    napi_create_int32(env, code, &out);
    return out;
}

napi_value NapiPollFileDialog(napi_env env, napi_callback_info info) {
    (void)info;
    uint64_t id = 0;
    int32_t kind = 0;
    int32_t multiple = 0;
    uint8_t nameBuf[512];
    size_t nameLen = 0;
    uint8_t filtersBuf[1024];
    size_t filtersLen = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_file_dialog(&id, &kind, &multiple,
                                         nameBuf, sizeof(nameBuf), &nameLen,
                                         filtersBuf, sizeof(filtersBuf), &filtersLen);
    }
    if (has == 0) {
        return MakeUndefined(env);
    }
    std::string nameStr(reinterpret_cast<const char*>(nameBuf), nameLen);
    std::string filtersStr(reinterpret_cast<const char*>(filtersBuf), filtersLen);
    OH_LOG_Print(LOG_APP, LOG_DEBUG, kLogDomain, kLogTag,
                 "PollFileDialog id=%{public}llu kind=%{public}d mult=%{public}d name=%{public}s filters=%{public}s",
                 static_cast<unsigned long long>(id), kind, multiple, nameStr.c_str(), filtersStr.c_str());
    napi_value obj = nullptr;
    napi_create_object(env, &obj);
    napi_value vId = nullptr, vKind = nullptr, vMult = nullptr, vName = nullptr, vFilters = nullptr;
    napi_create_double(env, static_cast<double>(id), &vId);
    napi_create_int32(env, kind, &vKind);
    napi_get_boolean(env, multiple != 0, &vMult);
    napi_create_string_utf8(env, nameStr.data(), nameStr.size(), &vName);
    napi_create_string_utf8(env, filtersStr.data(), filtersStr.size(), &vFilters);
    napi_set_named_property(env, obj, "id", vId);
    napi_set_named_property(env, obj, "kind", vKind);
    napi_set_named_property(env, obj, "multiple", vMult);
    napi_set_named_property(env, obj, "fileName", vName);
    napi_set_named_property(env, obj, "filters", vFilters);
    return obj;
}

napi_value NapiOnForeground(napi_env env, napi_callback_info info) {
    (void)info;
    g_foreground.store(true);
    g_frameNeeded.store(true);
    // A vsync requested before backgrounding may never deliver its callback; clear so resume re-arms.
    g_vsyncPending.store(false);
    PumpFrameOnUi(0);
    return MakeUndefined(env);
}

napi_value NapiSetSurfaceOrigin(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        double x = 0.0;
        double y = 0.0;
        napi_get_value_double(env, args[0], &x);
        napi_get_value_double(env, args[1], &y);
        g_originXvp.store(x);
        g_originYvp.store(y);
    }
    return MakeUndefined(env);
}

napi_value NapiSetKeyboardInset(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 1) {
        double points = 0.0;
        napi_get_value_double(env, args[0], &points);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_keyboard_inset(static_cast<float>(points));
        }
        g_frameNeeded.store(true);
        if (g_wakeAsyncInited) {
            uv_async_send(&g_wakeAsync);
        }
    }
    return MakeUndefined(env);
}

napi_value NapiSetDarkMode(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    bool dark = false;
    if (argc >= 1 && napi_get_value_bool(env, args[0], &dark) == napi_ok) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_dark_mode(dark ? 1 : 0);
        }
        g_frameNeeded.store(true);
        RuneHostPumpFrameNow();
    }
    return MakeUndefined(env);
}

napi_value NapiSendImeText(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string text;
    if (argc >= 1 && ReadStringArg(env, args[0], text)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_commit_text(text.data(), text.size());
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiSetImeComposing(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string text;
    if (argc >= 1 && ReadStringArg(env, args[0], text)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_composing_text(text.data(), text.size());
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiDeleteSurrounding(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        int32_t before = 0;
        int32_t after = 0;
        napi_get_value_int32(env, args[0], &before);
        napi_get_value_int32(env, args[1], &after);
        if (before < 0) {
            before = 0;
        }
        if (after < 0) {
            after = 0;
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_delete(before, after);
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiSetAppDirs(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string configDir;
    std::string dataDir;
    std::string cacheDir;
    if (argc >= 3 && ReadStringArg(env, args[0], configDir) &&
        ReadStringArg(env, args[1], dataDir) && ReadStringArg(env, args[2], cacheDir)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_set_app_dirs(configDir.data(), dataDir.data(), cacheDir.data());
    }
    return MakeUndefined(env);
}

napi_value NapiFinishIme(napi_env env, napi_callback_info info) {
    (void)info;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_finish();
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

napi_value NapiCancelIme(napi_env env, napi_callback_info info) {
    (void)info;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rune_ohos_ime_cancel();
    }
    RuneHostPumpFrameNow();
    return MakeUndefined(env);
}

// Fallback path for ArkTS `onTouch` when native DispatchTouchEvent is not wired.
// Args: (action: number, pointerId: number, xVp: number, yVp: number)
napi_value NapiDispatchTouch(napi_env env, napi_callback_info info) {
    if (g_nativeTouchActive.load()) {
        return MakeUndefined(env);
    }
    size_t argc = 4;
    napi_value args[4] = {nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 4) {
        int32_t action = -1;
        napi_get_value_int32(env, args[0], &action);
        double pid = 0.0;
        napi_get_value_double(env, args[1], &pid);
        uint64_t pointerId = pid > 0.0 ? static_cast<uint64_t>(pid) : 0;
        double x = 0.0;
        double y = 0.0;
        napi_get_value_double(env, args[2], &x);
        napi_get_value_double(env, args[3], &y);
        if (action >= 0 && action <= 3) {
            double scale = 1.0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                DispatchTouchFilteredLocked(action, pointerId,
                                            static_cast<float>(x), static_cast<float>(y));
                scale = g_scale > 0.0 ? g_scale : 1.0;
            }
            g_frameNeeded.store(true);
            if (action == 0 || action == 1) {
                PumpFrameOnUi(0);
            } else {
                RequestVSyncIfNeeded();
            }
            RuneImeBridge_Sync(scale, g_originXvp.load(), g_originYvp.load());
        }
    }
    return MakeUndefined(env);
}


// Modern OH_ArkUI_SurfaceHolder bridge (API 19+, recommended over legacy
// `libraryname` XComponent loading which avoids native external-event loading).
OH_ArkUI_SurfaceHolder* g_surfaceHolder = nullptr;
OH_ArkUI_SurfaceCallback* g_surfaceCb = nullptr;
ArkUI_NodeHandle g_xcNode = nullptr;
ArkUI_NodeContentHandle g_nodeContent = nullptr;
ArkUI_NativeNodeAPI_1* g_nodeApi = nullptr;
ArkUI_NativeGestureAPI_1* g_gestureApi = nullptr;
ArkUI_GestureRecognizer* g_pinchGesture = nullptr;

bool ReadNativeWindowSizePxLocked(OHNativeWindow* win, int32_t* w, int32_t* h) {
    if (win == nullptr) {
        return false;
    }
    int32_t nw = 0;
    int32_t nh = 0;
    if (OH_NativeWindow_NativeWindowHandleOpt(win, GET_BUFFER_GEOMETRY, &nh, &nw) == 0 &&
        nw > 0 && nh > 0) {
        *w = nw;
        *h = nh;
        return true;
    }
    return false;
}

void OnHolderCreatedCB(OH_ArkUI_SurfaceHolder* holder) {
    if (holder == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* window = static_cast<void*>(OH_ArkUI_XComponent_GetNativeWindow(holder));
        int32_t w = 0;
        int32_t h = 0;
        if (!ReadNativeWindowSizePxLocked(static_cast<OHNativeWindow*>(window), &w, &h)) {
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                         "Holder SurfaceCreated: geometry not ready, deferring to SurfaceChanged");
            return;
        }
        g_window = window;
        g_widthPx = w;
        g_heightPx = h;
        double scale = ScaleLocked();
        g_surfaceAlive = (window != nullptr);
        if (g_surfaceAlive) {
            int32_t rc = rune_ohos_surface_created(window, w, h, scale);
            OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                         "Holder SurfaceCreated: %{public}dx%{public}d scale=%{public}.3f rc=%{public}d",
                         w, h, scale, rc);
        }
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnHolderChangedCB(OH_ArkUI_SurfaceHolder* holder, uint64_t widthVp, uint64_t heightVp) {
    if (holder == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        EnsureStartedLocked();
        void* target = static_cast<void*>(OH_ArkUI_XComponent_GetNativeWindow(holder));
        if (target == nullptr) {
            target = g_window;
        }
        double scale = ScaleLocked();
        int32_t w = static_cast<int32_t>(static_cast<double>(widthVp) * scale);
        int32_t h = static_cast<int32_t>(static_cast<double>(heightVp) * scale);
        int32_t bufW = 0;
        int32_t bufH = 0;
        if (ReadNativeWindowSizePxLocked(static_cast<OHNativeWindow*>(target), &bufW, &bufH)) {
            w = bufW;
            h = bufH;
        }
        g_component = nullptr;
        g_window = target;
        g_widthPx = w;
        g_heightPx = h;
        if (!g_surfaceAlive) {
            g_surfaceAlive = (target != nullptr);
            if (g_surfaceAlive) {
                rune_ohos_surface_created(target, w, h, scale);
            }
        } else {
            rune_ohos_surface_changed(target, w, h, scale);
        }
        OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag,
                     "Holder SurfaceChanged: %{public}dx%{public}d vp=%{public}dx%{public}d scale=%{public}.3f",
                     w, h, static_cast<int32_t>(widthVp), static_cast<int32_t>(heightVp), scale);
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
}

void OnHolderDestroyedCB(OH_ArkUI_SurfaceHolder* holder) {
    (void)holder;
    RuneImeBridge_HideAndDetach();
    std::lock_guard<std::mutex> lock(g_mutex);
    CancelActiveFingersLocked();
    g_pinchGestureActive = false;
    g_suppressTouchForPinch = false;
    g_lastTouchPinchScale = 1.0f;
    if (g_surfaceAlive && g_window != nullptr) {
        rune_ohos_surface_destroyed(g_window);
    }
    g_surfaceAlive = false;
    g_window = nullptr;
    g_widthPx = 0;
    g_heightPx = 0;
    OH_LOG_Print(LOG_APP, LOG_WARN, kLogDomain, kLogTag, "Holder SurfaceDestroyed");
}

void DisposeHolderUnlocked() {
    OH_ArkUI_SurfaceHolder* holder = g_surfaceHolder;
    OH_ArkUI_SurfaceCallback* cb = g_surfaceCb;
    g_surfaceHolder = nullptr;
    g_surfaceCb = nullptr;
    // Callback detach/dispose must run without holding g_mutex to avoid re-entrant locks.
    if (holder != nullptr && cb != nullptr) {
        OH_ArkUI_SurfaceHolder_RemoveSurfaceCallback(holder, cb);
    }
    if (holder != nullptr) {
        OH_ArkUI_SurfaceHolder_Dispose(holder);
    }
    if (cb != nullptr) {
        OH_ArkUI_SurfaceCallback_Dispose(cb);
    }
}

uint32_t ReadAxisModsMask(const ArkUI_UIInputEvent* ev) {
    uint64_t keys = 0;
    uint32_t mask = g_lastModsMask.load();
    if (ev != nullptr && OH_ArkUI_UIInputEvent_GetModifierKeyStates(ev, &keys) == 0) {
        mask = 0;
        if ((keys & ARKUI_MODIFIER_KEY_SHIFT) != 0) { mask |= 1u; }
        if ((keys & ARKUI_MODIFIER_KEY_CTRL) != 0) { mask |= 2u; }
        if ((keys & ARKUI_MODIFIER_KEY_ALT) != 0) { mask |= 4u; }
        if ((keys & ARKUI_MODIFIER_KEY_FN) != 0) { mask |= 8u; }
    }
    return mask;
}

void OnXcPinchGesture(ArkUI_GestureEvent* event, void* /*extraParams*/) {
    if (event == nullptr) {
        return;
    }
    const ArkUI_UIInputEvent* rawEv = OH_ArkUI_GestureEvent_GetRawInputEvent(event);
    int32_t sourceType = rawEv != nullptr ? OH_ArkUI_UIInputEvent_GetSourceType(rawEv)
                                          : UI_INPUT_EVENT_SOURCE_TYPE_UNKNOWN;
    int32_t toolType = rawEv != nullptr ? OH_ArkUI_UIInputEvent_GetToolType(rawEv)
                                        : UI_INPUT_EVENT_TOOL_TYPE_UNKNOWN;
    // Mouse Ctrl+Wheel and touchpad pinch stay exclusively on NODE_ON_AXIS.
    if (sourceType == UI_INPUT_EVENT_SOURCE_TYPE_MOUSE ||
        toolType == UI_INPUT_EVENT_TOOL_TYPE_MOUSE ||
        toolType == UI_INPUT_EVENT_TOOL_TYPE_TOUCHPAD) {
        return;
    }

    ArkUI_GestureEventActionType actionType = OH_ArkUI_GestureEvent_GetActionType(event);
    float rawScale = OH_ArkUI_PinchGesture_GetScale(event);
    float rawCx = OH_ArkUI_PinchGesture_GetCenterX(event);
    float rawCy = OH_ArkUI_PinchGesture_GetCenterY(event);

    bool dispatched = false;
    bool pumpNow = false;
    float cxVp = 0.0f;
    float cyVp = 0.0f;
    float sentDelta = 0.0f;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_surfaceAlive) {
            return;
        }
        double density = ScaleLocked();
        float widthVp = static_cast<float>(g_widthPx / density);
        float heightVp = static_cast<float>(g_heightPx / density);
        bool hasCenter = std::isfinite(rawCx) && std::isfinite(rawCy) && (rawCx != 0.0f || rawCy != 0.0f);
        // OH_ArkUI_PinchGesture_GetCenterX/Y always returns physical px relative to the node.
        cxVp = hasCenter ? static_cast<float>(rawCx / density) : widthVp * 0.5f;
        cyVp = hasCenter ? static_cast<float>(rawCy / density) : heightVp * 0.5f;
        if (widthVp > 2.0f) {
            cxVp = std::fmax(1.0f, std::fmin(cxVp, widthVp - 1.0f));
        }
        if (heightVp > 2.0f) {
            cyVp = std::fmax(1.0f, std::fmin(cyVp, heightVp - 1.0f));
        }

        if (actionType == GESTURE_EVENT_ACTION_ACCEPT) {
            g_pinchGestureActive = true;
            g_suppressTouchForPinch = true;
            CancelActiveFingersLocked();
            float currScale = (std::isfinite(rawScale) && rawScale > 0.05f && rawScale < 20.0f)
                                  ? rawScale
                                  : 1.0f;
            float delta = currScale - 1.0f;
            if (std::fabs(delta) < 1e-6f) {
                delta = 1e-6f;
            }
            g_lastTouchPinchScale = currScale;
            g_lastTouchPinchX = cxVp;
            g_lastTouchPinchY = cyVp;
            sentDelta = delta;
            // Pure magnify (dx=0, dy=0) so Darkline's on_wheel -> apply_scroll never resets pinch=1.0.
            rune_ohos_axis(cxVp, cyVp, 0.0f, 0.0f, delta, 0 /* Began */);
            dispatched = true;
        } else if (actionType == GESTURE_EVENT_ACTION_UPDATE) {
            if (!g_pinchGestureActive) {
                g_pinchGestureActive = true;
                g_suppressTouchForPinch = true;
                CancelActiveFingersLocked();
                float currScale = (std::isfinite(rawScale) && rawScale > 0.05f && rawScale < 20.0f)
                                      ? rawScale
                                      : 1.0f;
                g_lastTouchPinchScale = currScale;
                g_lastTouchPinchX = cxVp;
                g_lastTouchPinchY = cyVp;
                sentDelta = 1e-6f;
                rune_ohos_axis(cxVp, cyVp, 0.0f, 0.0f, 1e-6f, 0 /* Began */);
                dispatched = true;
            } else if (std::isfinite(rawScale) && rawScale > 0.05f && rawScale < 20.0f &&
                       g_lastTouchPinchScale > 0.05f) {
                float delta = (rawScale / g_lastTouchPinchScale) - 1.0f;
                delta = std::fmax(-0.5f, std::fmin(delta, 1.0f));
                g_lastTouchPinchScale = rawScale;
                g_lastTouchPinchX = cxVp;
                g_lastTouchPinchY = cyVp;
                if (std::isfinite(delta) && std::fabs(delta) > 1e-6f) {
                    sentDelta = delta;
                    rune_ohos_axis(cxVp, cyVp, 0.0f, 0.0f, delta, 1 /* Moved */);
                    dispatched = true;
                }
            }
        } else if (actionType == GESTURE_EVENT_ACTION_END ||
                   actionType == GESTURE_EVENT_ACTION_CANCEL) {
            if (g_pinchGestureActive) {
                float endX = hasCenter ? cxVp : g_lastTouchPinchX;
                float endY = hasCenter ? cyVp : g_lastTouchPinchY;
                // Tiny non-zero delta guarantees rune_ohos_axis delivers GesturePhase::Ended -> commit_pinch().
                sentDelta = 1e-7f;
                rune_ohos_axis(endX, endY, 0.0f, 0.0f, 1e-7f, 2 /* Ended */);
                g_pinchGestureActive = false;
                g_lastTouchPinchScale = 1.0f;
                dispatched = true;
                pumpNow = true;
            }
        }
    }
    if (g_pinchLogCount.fetch_add(1) < 20) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "PinchGesture act=%{public}d src=%{public}d tool=%{public}d "
                     "scale=%{public}.4f delta=%{public}.4f "
                     "rawC=(%{public}.1f,%{public}.1f) vpC=(%{public}.1f,%{public}.1f)",
                     static_cast<int>(actionType), sourceType, toolType,
                     rawScale, sentDelta, rawCx, rawCy, cxVp, cyVp);
    }
    if (dispatched) {
        g_frameNeeded.store(true);
        if (pumpNow) {
            PumpFrameOnUi(0);
        } else {
            RequestVSyncIfNeeded();
        }
    }
}

void OnXcNodeEvent(ArkUI_NodeEvent* event) {
    if (event == nullptr) {
        return;
    }
    ArkUI_NodeEventType type = OH_ArkUI_NodeEvent_GetEventType(event);
    switch (type) {
        case NODE_ON_AXIS: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            if (inputEv == nullptr) {
                return;
            }
            g_nativeAxisActive.store(true);
            float x = OH_ArkUI_PointerEvent_GetX(inputEv);
            float y = OH_ArkUI_PointerEvent_GetY(inputEv);
            int32_t action = OH_ArkUI_AxisEvent_GetAxisAction(inputEv);
            int32_t phase = 1;
            if (action == UI_AXIS_EVENT_ACTION_BEGIN) {
                phase = 0;
            } else if (action == UI_AXIS_EVENT_ACTION_END) {
                phase = 2;
            } else if (action == UI_AXIS_EVENT_ACTION_CANCEL) {
                phase = 3;
            }
            uint32_t modsMask = ReadAxisModsMask(inputEv);
            int32_t toolType = OH_ArkUI_UIInputEvent_GetToolType(inputEv);
            int32_t scrollStep = OH_ArkUI_AxisEvent_GetScrollStep(inputEv);
            double rawV = OH_ArkUI_AxisEvent_GetVerticalAxisValue(inputEv);
            double rawH = OH_ArkUI_AxisEvent_GetHorizontalAxisValue(inputEv);
            double ratio = OH_ArkUI_AxisEvent_GetPinchAxisScaleValue(inputEv);
            // Trust toolType over scrollStep: HarmonyOS reports non-zero global scrollStep even for touchpad (tool=4).
            bool isMouseWheel = (toolType == UI_INPUT_EVENT_TOOL_TYPE_MOUSE) ||
                                (toolType == UI_INPUT_EVENT_TOOL_TYPE_UNKNOWN && scrollStep > 0);
            float dx = 0.0f;
            float dy = 0.0f;
            float ticksX = 0.0f;
            float ticksY = 0.0f;
            float pinchDelta = 0.0f;
            double scaleUsed = 1.0;
            bool dispatched = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                scaleUsed = ScaleLocked();
                if (x != 0.0f || y != 0.0f) {
                    g_lastPointerX = x;
                    g_lastPointerY = y;
                } else {
                    x = g_lastPointerX;
                    y = g_lastPointerY;
                }
                if (phase == 0) {
                    g_lastNativePinchRatio = 0.0;
                }
                if (isMouseWheel) {
                    // HarmonyOS mouse wheel reports degrees (+ = backward/scroll down).
                    // 20 vp per 15 deg gives 60 vp/notch at default scrollStep=3 with notched gliding.
                    dx = static_cast<float>(-(rawH / 15.0) * 20.0);
                    dy = static_cast<float>(-(rawV / 15.0) * 20.0);
                    double degPerNotch = 15.0 * (scrollStep > 0 ? scrollStep : 1);
                    ticksX = static_cast<float>(-rawH / degPerNotch);
                    ticksY = static_cast<float>(-rawV / degPerNotch);
                    if (dx != 0.0f || dy != 0.0f) {
                        rune_ohos_wheel(x, y, dx, dy, ticksX, ticksY, 1, 2u /* notch */, modsMask);
                        dispatched = true;
                    }
                } else {
                    // Touchpad two-finger axis reports px (+ = down/right content scroll); convert to Rune vp and negate.
                    dx = static_cast<float>(-(rawH / scaleUsed));
                    dy = static_cast<float>(-(rawV / scaleUsed));
                    if (ratio > 0.0) {
                        if (g_lastNativePinchRatio > 0.0) {
                            pinchDelta = static_cast<float>(ratio / g_lastNativePinchRatio - 1.0);
                        }
                        g_lastNativePinchRatio = ratio;
                    }
                    if (phase == 2 || phase == 3) {
                        g_lastNativePinchRatio = 0.0;
                    }
                    if (pinchDelta != 0.0f) {
                        rune_ohos_axis(x, y, 0.0f, 0.0f, pinchDelta, phase == 3 ? 2 : phase);
                        dispatched = true;
                    }
                    if (dx != 0.0f || dy != 0.0f || phase != 1) {
                        rune_ohos_wheel(x, y, dx, dy, 0.0f, 0.0f, phase, 1u /* precise */, modsMask);
                        dispatched = true;
                    }
                }
            }
            if ((dx != 0.0f || dy != 0.0f || pinchDelta != 0.0f || phase != 1) && g_axisLogCount.fetch_add(1) < 12) {
                OH_LOG_Print(LOG_APP, LOG_DEBUG, kLogDomain, kLogTag,
                             "Axis tool=%{public}d mouse=%{public}d step=%{public}d act=%{public}d phase=%{public}d "
                             "mods=%{public}u scale=%{public}.2f xy=(%{public}.1f,%{public}.1f) "
                             "raw=(%{public}.2f,%{public}.2f) d=(%{public}.2f,%{public}.2f) ticks=(%{public}.2f,%{public}.2f) "
                             "pinch=%{public}.4f",
                             toolType, isMouseWheel ? 1 : 0, scrollStep, action, phase,
                             modsMask, scaleUsed, x, y, rawH, rawV, dx, dy, ticksX, ticksY, pinchDelta);
            }
            if (dispatched) {
                g_frameNeeded.store(true);
                RequestVSyncIfNeeded();
            }
            break;
        }
        case NODE_ON_COASTING_AXIS_EVENT: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            ArkUI_CoastingAxisEvent* coast = inputEv != nullptr ? OH_ArkUI_UIInputEvent_GetCoastingAxisEvent(inputEv) : nullptr;
            if (coast == nullptr) {
                return;
            }
            ArkUI_CoastingAxisEventPhase cphase = OH_ArkUI_CoastingAxisEvent_GetPhase(coast);
            int32_t phase = 1;
            if (cphase == ARKUI_COASTING_AXIS_EVENT_PHASE_BEGIN) {
                phase = 0;
            } else if (cphase == ARKUI_COASTING_AXIS_EVENT_PHASE_END) {
                phase = 2;
            }
            uint32_t modsMask = ReadAxisModsMask(inputEv);
            float rawDx = OH_ArkUI_CoastingAxisEvent_GetDeltaX(coast);
            float rawDy = OH_ArkUI_CoastingAxisEvent_GetDeltaY(coast);
            float x = OH_ArkUI_PointerEvent_GetX(inputEv);
            float y = OH_ArkUI_PointerEvent_GetY(inputEv);
            float dx = 0.0f;
            float dy = 0.0f;
            bool sent = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (x == 0.0f && y == 0.0f) {
                    x = g_lastPointerX;
                    y = g_lastPointerY;
                }
                double scale = ScaleLocked();
                dx = static_cast<float>(-rawDx / scale);
                dy = static_cast<float>(-rawDy / scale);
                if (dx != 0.0f || dy != 0.0f || phase == 0 || phase == 2) {
                    rune_ohos_wheel(x, y, dx, dy, 0.0f, 0.0f, phase, 1u | 4u /* precise | momentum */, modsMask);
                    sent = true;
                }
            }
            if (sent) {
                if (g_coastLogCount.fetch_add(1) < 8) {
                    OH_LOG_Print(LOG_APP, LOG_DEBUG, kLogDomain, kLogTag,
                                 "Coast phase=%{public}d xy=(%{public}.1f,%{public}.1f) raw=(%{public}.2f,%{public}.2f) d=(%{public}.2f,%{public}.2f)",
                                 phase, x, y, rawDx, rawDy, dx, dy);
                }
                g_frameNeeded.store(true);
                RequestVSyncIfNeeded();
            }
            break;
        }
        case NODE_TOUCH_EVENT: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            if (inputEv == nullptr) {
                return;
            }
            if (OH_ArkUI_UIInputEvent_GetSourceType(inputEv) == UI_INPUT_EVENT_SOURCE_TYPE_MOUSE) {
                return;
            }
            g_nativeTouchActive.store(true);
            int32_t rawAction = OH_ArkUI_UIInputEvent_GetAction(inputEv);
            int32_t action = -1;
            switch (rawAction) {
                case UI_TOUCH_EVENT_ACTION_DOWN:
                    action = 0;
                    break;
                case UI_TOUCH_EVENT_ACTION_UP:
                    action = 1;
                    break;
                case UI_TOUCH_EVENT_ACTION_MOVE:
                    action = 2;
                    break;
                case UI_TOUCH_EVENT_ACTION_CANCEL:
                    action = 3;
                    break;
                default:
                    return;
            }
            int32_t rawTool = OH_ArkUI_UIInputEvent_GetToolType(inputEv);
            int32_t toolType = (rawTool == UI_INPUT_EVENT_TOOL_TYPE_PEN) ? 2 : 1;
            uint32_t count = OH_ArkUI_PointerEvent_GetPointerCount(inputEv);
            if (count == 0 && action != 3) {
                return;
            }
            int64_t timeNs = OH_ArkUI_UIInputEvent_GetEventTime(inputEv);
            bool logMulti = (count >= 2) && (g_touchLogCount.fetch_add(1) < 12);
            static std::atomic<int> g_penMoveLogCount{0};
            static int64_t g_lastPenTimeNs = 0;
            static float g_lastPenX = 0.0f;
            static float g_lastPenY = 0.0f;
            uint32_t penHistCount = 0;
            int64_t penDtMs = -1;
            float penJump = 0.0f;
            bool logPenMove = false;
            size_t downAfter = 0;
            bool dispatched = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (action == 3) {
                    dispatched = (g_downFingerCount > 0);
                    CancelActiveFingersLocked();
                    g_suppressTouchForPinch = false;
                } else if (count >= 2) {
                    // Hand multi-finger touchscreen input to native ArkUI PinchGesture so Rune's
                    // TwoFinger -> EmitTouchWheel -> apply_scroll path never wipes pinch=1.0.
                    g_suppressTouchForPinch = true;
                    dispatched = (g_downFingerCount > 0);
                    CancelActiveFingersLocked();
                } else {
                    bool skipForPinch = false;
                    if (g_pinchGestureActive || g_suppressTouchForPinch) {
                        if (action == 0 && !g_pinchGestureActive) {
                            g_suppressTouchForPinch = false;
                        } else {
                            if (action == 1) {
                                g_suppressTouchForPinch = false;
                            }
                            if (g_downFingerCount > 0) {
                                CancelActiveFingersLocked();
                                dispatched = true;
                            }
                            skipForPinch = true;
                        }
                    }
                    if (!skipForPinch) {
                        if (action == 0) {
                            for (uint32_t i = 0; i < count; ++i) {
                                int32_t pid = OH_ArkUI_PointerEvent_GetPointerId(inputEv, i);
                                if (pid < 0) {
                                    continue;
                                }
                                uint64_t upid = static_cast<uint64_t>(pid);
                                float x = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, i);
                                float y = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, i);
                                float pressure = OH_ArkUI_PointerEvent_GetPressure(inputEv, i);
                                float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, i);
                                float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, i);
                                if (toolType == 2) {
                                    g_lastPenTimeNs = timeNs;
                                    g_lastPenX = x;
                                    g_lastPenY = y;
                                }
                                int32_t fingerAct = (FindDownFingerLocked(upid) < 0) ? 0 : 2;
                                if (DispatchTouchExtFilteredLocked(fingerAct, upid, x, y,
                                                                   timeNs, toolType, pressure, tiltX, tiltY)) {
                                    dispatched = true;
                                }
                            }
                        } else if (action == 2) {
                            uint32_t histSize = OH_ArkUI_PointerEvent_GetHistorySize(inputEv);
                            bool histAscending = true;
                            if (histSize >= 2) {
                                int64_t tFirst = OH_ArkUI_PointerEvent_GetHistoryEventTime(inputEv, 0);
                                int64_t tLast = OH_ArkUI_PointerEvent_GetHistoryEventTime(inputEv, histSize - 1);
                                if (tFirst > 0 && tLast > 0) {
                                    histAscending = (tFirst <= tLast);
                                }
                            }
                            for (uint32_t i = 0; i < count; ++i) {
                                int32_t pid = OH_ArkUI_PointerEvent_GetPointerId(inputEv, i);
                                if (pid < 0) {
                                    continue;
                                }
                                uint64_t upid = static_cast<uint64_t>(pid);
                                // Replay all coalesced historical move samples before the current sample
                                // so high-speed stylus strokes preserve the full raw path instead of polygons.
                                if (histSize > 0 && FindDownFingerLocked(upid) >= 0) {
                                    for (uint32_t step = 0; step < histSize; ++step) {
                                        uint32_t h = histAscending ? step : (histSize - 1 - step);
                                        int64_t hTimeNs = OH_ArkUI_PointerEvent_GetHistoryEventTime(inputEv, h);
                                        if (hTimeNs <= 0 || (timeNs > 0 && hTimeNs > timeNs)) {
                                            hTimeNs = timeNs;
                                        }
                                        uint32_t hCount = OH_ArkUI_PointerEvent_GetHistoryPointerCount(inputEv, h);
                                        for (uint32_t j = 0; j < hCount; ++j) {
                                            if (OH_ArkUI_PointerEvent_GetHistoryPointerId(inputEv, j, h) != pid) {
                                                continue;
                                            }
                                            float hx = OH_ArkUI_PointerEvent_GetHistoryX(inputEv, j, h);
                                            float hy = OH_ArkUI_PointerEvent_GetHistoryY(inputEv, j, h);
                                            float hPressure = OH_ArkUI_PointerEvent_GetHistoryPressure(inputEv, j, h);
                                            float hTiltX = OH_ArkUI_PointerEvent_GetHistoryTiltX(inputEv, j, h);
                                            float hTiltY = OH_ArkUI_PointerEvent_GetHistoryTiltY(inputEv, j, h);
                                            if (DispatchTouchExtFilteredLocked(2, upid, hx, hy,
                                                                               hTimeNs, toolType, hPressure, hTiltX, hTiltY)) {
                                                dispatched = true;
                                                if (toolType == 2) {
                                                    ++penHistCount;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                                float x = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, i);
                                float y = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, i);
                                float pressure = OH_ArkUI_PointerEvent_GetPressure(inputEv, i);
                                float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, i);
                                float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, i);
                                if (toolType == 2) {
                                    float dx = x - g_lastPenX;
                                    float dy = y - g_lastPenY;
                                    penJump = std::sqrt(dx * dx + dy * dy);
                                    if (g_lastPenTimeNs > 0 && timeNs >= g_lastPenTimeNs) {
                                        penDtMs = (timeNs - g_lastPenTimeNs) / 1000000;
                                    }
                                    g_lastPenTimeNs = timeNs;
                                    g_lastPenX = x;
                                    g_lastPenY = y;
                                    if ((penHistCount > 0 || penDtMs >= 20 || penJump >= 40.0f) &&
                                        g_penMoveLogCount.fetch_add(1) < 20) {
                                        logPenMove = true;
                                    }
                                }
                                if (FindDownFingerLocked(upid) < 0) {
                                    if (DispatchTouchExtFilteredLocked(0, upid, x, y,
                                                                       timeNs, toolType, pressure, tiltX, tiltY)) {
                                        dispatched = true;
                                    }
                                }
                                if (DispatchTouchExtFilteredLocked(2, upid, x, y,
                                                                   timeNs, toolType, pressure, tiltX, tiltY)) {
                                    dispatched = true;
                                }
                            }
                        } else {
                            // action == 1 (UP)
                            uint32_t changedIdx = 0;
                            int32_t rc = OH_ArkUI_PointerEvent_GetChangedPointerId(inputEv, &changedIdx);
                            bool liftedAny = false;
                            if (rc == 0) {
                                if (changedIdx < count) {
                                    int32_t pid = OH_ArkUI_PointerEvent_GetPointerId(inputEv, changedIdx);
                                    if (pid >= 0 && FindDownFingerLocked(static_cast<uint64_t>(pid)) >= 0) {
                                        float x = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, changedIdx);
                                        float y = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, changedIdx);
                                        float pressure = OH_ArkUI_PointerEvent_GetPressure(inputEv, changedIdx);
                                        float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, changedIdx);
                                        float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, changedIdx);
                                        if (DispatchTouchExtFilteredLocked(1, static_cast<uint64_t>(pid), x, y,
                                                                           timeNs, toolType, pressure, tiltX, tiltY)) {
                                            liftedAny = true;
                                            dispatched = true;
                                        }
                                    }
                                } else if (FindDownFingerLocked(static_cast<uint64_t>(changedIdx)) >= 0) {
                                    float x = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, 0);
                                    float y = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, 0);
                                    float pressure = OH_ArkUI_PointerEvent_GetPressure(inputEv, 0);
                                    float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, 0);
                                    float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, 0);
                                    if (DispatchTouchExtFilteredLocked(1, static_cast<uint64_t>(changedIdx), x, y,
                                                                       timeNs, toolType, pressure, tiltX, tiltY)) {
                                        liftedAny = true;
                                        dispatched = true;
                                    }
                                }
                            }
                            uint64_t missingIds[32] = {};
                            size_t missingCount = 0;
                            for (size_t k = 0; k < g_downFingerCount; ++k) {
                                uint64_t tracked = g_downFingerIds[k];
                                bool present = false;
                                for (uint32_t i = 0; i < count; ++i) {
                                    int32_t pid = OH_ArkUI_PointerEvent_GetPointerId(inputEv, i);
                                    if (pid >= 0 && static_cast<uint64_t>(pid) == tracked) {
                                        present = true;
                                        break;
                                    }
                                }
                                if (!present && missingCount < 32) {
                                    missingIds[missingCount++] = tracked;
                                }
                            }
                            for (size_t m = 0; m < missingCount; ++m) {
                                if (DispatchTouchExtFilteredLocked(1, missingIds[m], 0.0f, 0.0f,
                                                                   timeNs, toolType, 0.0f, 0.0f, 0.0f)) {
                                    liftedAny = true;
                                    dispatched = true;
                                }
                            }
                            if (!liftedAny && count == 1 && g_downFingerCount == 1) {
                                uint64_t onlyId = g_downFingerIds[0];
                                float x = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, 0);
                                float y = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, 0);
                                float pressure = OH_ArkUI_PointerEvent_GetPressure(inputEv, 0);
                                float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, 0);
                                float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, 0);
                                if (DispatchTouchExtFilteredLocked(1, onlyId, x, y,
                                                                   timeNs, toolType, pressure, tiltX, tiltY)) {
                                    dispatched = true;
                                }
                            }
                        }
                    }
                }
                downAfter = g_downFingerCount;
            }
            if (logMulti) {
                int32_t id0 = OH_ArkUI_PointerEvent_GetPointerId(inputEv, 0);
                float x0 = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, 0);
                float y0 = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, 0);
                int32_t id1 = OH_ArkUI_PointerEvent_GetPointerId(inputEv, 1);
                float x1 = OH_ArkUI_PointerEvent_GetXByIndex(inputEv, 1);
                float y1 = OH_ArkUI_PointerEvent_GetYByIndex(inputEv, 1);
                OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                             "MultiTouch act=%{public}d cnt=%{public}u down=%{public}zu "
                             "p0=(%{public}d:%{public}.1f,%{public}.1f) p1=(%{public}d:%{public}.1f,%{public}.1f)",
                             action, count, downAfter, id0, x0, y0, id1, x1, y1);
            }
            if (logPenMove) {
                OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                             "PenMove hist=%{public}u dt=%{public}lldms jump=%{public}.1f",
                             penHistCount, static_cast<long long>(penDtMs), penJump);
            }
            if (dispatched) {
                g_frameNeeded.store(true);
                RequestVSyncIfNeeded();
            }
            break;
        }
        case NODE_ON_HOVER_EVENT: {
            ArkUI_UIInputEvent* inputEv = OH_ArkUI_NodeEvent_GetInputEvent(event);
            if (inputEv == nullptr) {
                return;
            }
            if (OH_ArkUI_UIInputEvent_GetToolType(inputEv) != UI_INPUT_EVENT_TOOL_TYPE_PEN) {
                return;
            }
            int32_t pid = OH_ArkUI_PointerEvent_GetPointerId(inputEv, 0);
            float x = OH_ArkUI_PointerEvent_GetX(inputEv);
            float y = OH_ArkUI_PointerEvent_GetY(inputEv);
            float tiltX = OH_ArkUI_PointerEvent_GetTiltX(inputEv, 0);
            float tiltY = OH_ArkUI_PointerEvent_GetTiltY(inputEv, 0);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                rune_ohos_pen_hover(static_cast<uint64_t>(pid), x, y, tiltX, tiltY);
            }
            g_frameNeeded.store(true);
            RequestVSyncIfNeeded();
            break;
        }
        default:
            break;
    }
}

napi_value NapiUnbindSurface(napi_env env, napi_callback_info info);

napi_value NapiBindSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1 || args[0] == nullptr) {
        return MakeUndefined(env);
    }
    ArkUI_NodeContentHandle content = nullptr;
    int32_t rcContent = OH_ArkUI_GetNodeContentFromNapiValue(env, args[0], &content);
    if (rcContent != 0 || content == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "GetNodeContentFromNapiValue failed: %{public}d", rcContent);
        return MakeUndefined(env);
    }

    // Clean up any previous binding without holding g_mutex.
    NapiUnbindSurface(env, nullptr);

    ArkUI_NativeNodeAPI_1* nodeApi = nullptr;
    OH_ArkUI_GetModuleInterface(ARKUI_NATIVE_NODE, ArkUI_NativeNodeAPI_1, nodeApi);
    if (nodeApi == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "Query ArkUI_NativeNodeAPI_1 failed");
        return MakeUndefined(env);
    }
    // Native-created XComponent node (required by OH_ArkUI_SurfaceHolder_Create);
    // ContentSlot stretches it to the slot bounds by default.
    ArkUI_NodeHandle xc = nodeApi->createNode(ARKUI_NODE_XCOMPONENT);
    if (xc == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "createNode(XCOMPONENT) failed");
        return MakeUndefined(env);
    }

    nodeApi->registerNodeEvent(xc, NODE_ON_AXIS, 1, nullptr);
    nodeApi->registerNodeEvent(xc, NODE_ON_COASTING_AXIS_EVENT, 2, nullptr);
    nodeApi->registerNodeEvent(xc, NODE_TOUCH_EVENT, 3, nullptr);
    nodeApi->registerNodeEvent(xc, NODE_ON_HOVER_EVENT, 4, nullptr);
    nodeApi->addNodeEventReceiver(xc, OnXcNodeEvent);

    ArkUI_NativeGestureAPI_1* gestureApi = nullptr;
    OH_ArkUI_GetModuleInterface(ARKUI_NATIVE_GESTURE, ArkUI_NativeGestureAPI_1, gestureApi);
    ArkUI_GestureRecognizer* pinch = nullptr;
    if (gestureApi != nullptr && gestureApi->createPinchGesture != nullptr) {
        pinch = gestureApi->createPinchGesture(2, 8.0);
        if (pinch != nullptr) {
            gestureApi->setGestureEventTarget(
                pinch,
                GESTURE_EVENT_ACTION_ACCEPT | GESTURE_EVENT_ACTION_UPDATE |
                    GESTURE_EVENT_ACTION_END | GESTURE_EVENT_ACTION_CANCEL,
                nullptr,
                OnXcPinchGesture);
            int32_t grc = gestureApi->addGestureToNode(xc, pinch, PARALLEL, NORMAL_GESTURE_MASK);
            OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                         "PinchGesture registered rc=%{public}d", grc);
            if (grc != 0) {
                gestureApi->dispose(pinch);
                pinch = nullptr;
            }
        }
    }

    OH_ArkUI_SurfaceHolder* holder = OH_ArkUI_SurfaceHolder_Create(xc);
    OH_ArkUI_SurfaceCallback* cb = OH_ArkUI_SurfaceCallback_Create();
    if (holder == nullptr || cb == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "SurfaceHolder create failed");
        if (holder != nullptr) { OH_ArkUI_SurfaceHolder_Dispose(holder); }
        if (cb != nullptr) { OH_ArkUI_SurfaceCallback_Dispose(cb); }
        if (gestureApi != nullptr && pinch != nullptr) {
            gestureApi->removeGestureFromNode(xc, pinch);
            gestureApi->dispose(pinch);
        }
        nodeApi->disposeNode(xc);
        return MakeUndefined(env);
    }
    OH_ArkUI_SurfaceCallback_SetSurfaceCreatedEvent(cb, OnHolderCreatedCB);
    OH_ArkUI_SurfaceCallback_SetSurfaceChangedEvent(cb, OnHolderChangedCB);
    OH_ArkUI_SurfaceCallback_SetSurfaceDestroyedEvent(cb, OnHolderDestroyedCB);
    g_surfaceHolder = holder;
    g_surfaceCb = cb;
    g_xcNode = xc;
    g_nodeContent = content;
    g_nodeApi = nodeApi;
    g_gestureApi = gestureApi;
    g_pinchGesture = pinch;
    OH_ArkUI_SurfaceHolder_AddSurfaceCallback(holder, cb);
    int32_t rcAdd = OH_ArkUI_NodeContent_AddNode(content, xc);
    if (rcAdd != 0) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "NodeContent_AddNode failed: %{public}d", rcAdd);
    }
    return MakeUndefined(env);
}

napi_value NapiUnbindSurface(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    RuneImeBridge_HideAndDetach();
    ArkUI_NodeHandle xc = g_xcNode;
    ArkUI_NodeContentHandle content = g_nodeContent;
    ArkUI_NativeNodeAPI_1* nodeApi = g_nodeApi;
    ArkUI_NativeGestureAPI_1* gestureApi = g_gestureApi;
    ArkUI_GestureRecognizer* pinch = g_pinchGesture;
    g_xcNode = nullptr;
    g_nodeContent = nullptr;
    g_nodeApi = nullptr;
    g_gestureApi = nullptr;
    g_pinchGesture = nullptr;
    DisposeHolderUnlocked();
    if (gestureApi != nullptr && pinch != nullptr) {
        if (xc != nullptr && gestureApi->removeGestureFromNode != nullptr) {
            gestureApi->removeGestureFromNode(xc, pinch);
        }
        if (gestureApi->dispose != nullptr) {
            gestureApi->dispose(pinch);
        }
    }
    if (nodeApi != nullptr && xc != nullptr) {
        nodeApi->removeNodeEventReceiver(xc, OnXcNodeEvent);
        nodeApi->unregisterNodeEvent(xc, NODE_ON_AXIS);
        nodeApi->unregisterNodeEvent(xc, NODE_ON_COASTING_AXIS_EVENT);
        nodeApi->unregisterNodeEvent(xc, NODE_TOUCH_EVENT);
        nodeApi->unregisterNodeEvent(xc, NODE_ON_HOVER_EVENT);
        if (content != nullptr) {
            OH_ArkUI_NodeContent_RemoveNode(content, xc);
        }
        nodeApi->disposeNode(xc);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        CancelActiveFingersLocked();
        g_pinchGestureActive = false;
        g_suppressTouchForPinch = false;
        g_lastTouchPinchScale = 1.0f;
        if (g_surfaceAlive && g_window != nullptr) {
            rune_ohos_surface_destroyed(g_window);
        }
        g_surfaceAlive = false;
        g_window = nullptr;
        g_widthPx = 0;
        g_heightPx = 0;
    }
    return MakeUndefined(env);
}

void BindNativeXComponent(napi_env env, napi_value exports) {
    // `Init` runs twice: once for `import ... from 'libentry.so'` (plain JS exports,
    // no __NATIVE_XCOMPONENT_OBJ__) and once for the XComponent bridge context.
    bool hasXComponentObj = false;
    if (napi_has_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &hasXComponentObj) != napi_ok ||
        !hasXComponentObj) {
        OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag,
                     "Module Init for JS exports only (no XComponent context)");
        return;
    }
    OH_NativeXComponent* component = nullptr;
    napi_value exportInstance = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &exportInstance) != napi_ok ||
        exportInstance == nullptr ||
        napi_unwrap(env, exportInstance, reinterpret_cast<void**>(&component)) != napi_ok ||
        component == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "Failed to unwrap OH_NativeXComponent from XComponent exports");
        return;
    }
    if (component == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "Failed to unwrap OH_NativeXComponent from exports");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_component = component;
    }
    int32_t rc = OH_NativeXComponent_RegisterCallback(component, &g_xcomponentCallback);
    if (rc != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag,
                     "OH_NativeXComponent_RegisterCallback failed: %{public}d", rc);
        return;
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Registered OH_NativeXComponent callbacks");
}

napi_property_descriptor Prop(const char* name, napi_callback method) {
    napi_property_descriptor d{};
    d.utf8name = name;
    d.method = method;
    d.attributes = napi_default;
    return d;
}

napi_value NapiRegisterOcrHandler(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 1 || args[0] == nullptr) {
        return MakeUndefined(env);
    }
    napi_valuetype vtype = napi_undefined;
    if (napi_typeof(env, args[0], &vtype) != napi_ok || vtype != napi_function) {
        return MakeUndefined(env);
    }
    napi_value resourceName = nullptr;
    napi_create_string_utf8(env, "DarklineCoreVisionOcr", NAPI_AUTO_LENGTH, &resourceName);
    napi_threadsafe_function newTsfn = nullptr;
    if (napi_create_threadsafe_function(env, args[0], nullptr, resourceName, 0, 1,
                                        nullptr, nullptr, nullptr, CallOcrJs, &newTsfn) != napi_ok ||
        newTsfn == nullptr) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "napi_create_threadsafe_function failed for OCR");
        return MakeUndefined(env);
    }
    napi_threadsafe_function oldTsfn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ocrMutex);
        g_ocrShuttingDown = false;
        oldTsfn = g_ocrTsfn;
        g_ocrTsfn = newTsfn;
    }
    if (oldTsfn != nullptr) {
        napi_release_threadsafe_function(oldTsfn, napi_tsfn_abort);
    }
    return MakeUndefined(env);
}

napi_value NapiCompleteOcr(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc < 3) {
        return MakeUndefined(env);
    }
    double idVal = 0.0;
    bool ok = false;
    std::string payload;
    napi_get_value_double(env, args[0], &idVal);
    napi_get_value_bool(env, args[1], &ok);
    ReadStringArg(env, args[2], payload);
    uint64_t id = idVal > 0.0 ? static_cast<uint64_t>(idVal) : 0;
    std::shared_ptr<OcrJob> job;
    {
        std::lock_guard<std::mutex> lock(g_ocrMutex);
        auto it = g_ocrJobs.find(id);
        if (it != g_ocrJobs.end()) {
            job = it->second;
        }
    }
    if (job) {
        std::lock_guard<std::mutex> lk(job->mu);
        job->ok = ok;
        job->payload = std::move(payload);
        job->done = true;
        job->cv.notify_all();
    }
    return MakeUndefined(env);
}

napi_value NapiPollOpenUrl(napi_env env, napi_callback_info info) {
    (void)info;
    uint8_t buf[4096];
    size_t len = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_open_url(buf, sizeof(buf), &len);
    }
    if (has == 0 || len == 0) {
        return MakeUndefined(env);
    }
    napi_value out = nullptr;
    napi_create_string_utf8(env, reinterpret_cast<const char*>(buf), len, &out);
    return out;
}

napi_value NapiPollOpenPath(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t action = 0;
    uint8_t buf[4096];
    size_t len = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_open_path(&action, buf, sizeof(buf), &len);
    }
    if (has == 0 || len == 0) {
        return MakeUndefined(env);
    }
    napi_value obj = nullptr, vAction = nullptr, vPath = nullptr;
    napi_create_object(env, &obj);
    napi_create_int32(env, action, &vAction);
    napi_create_string_utf8(env, reinterpret_cast<const char*>(buf), len, &vPath);
    napi_set_named_property(env, obj, "action", vAction);
    napi_set_named_property(env, obj, "path", vPath);
    return obj;
}

napi_value NapiPollPrint(napi_env env, napi_callback_info info) {
    (void)info;
    uint64_t id = 0;
    uint8_t pathBuf[4096];
    size_t pathLen = 0;
    uint8_t titleBuf[1024];
    size_t titleLen = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_print(&id, pathBuf, sizeof(pathBuf), &pathLen,
                                   titleBuf, sizeof(titleBuf), &titleLen);
    }
    if (has == 0 || pathLen == 0) {
        return MakeUndefined(env);
    }
    napi_value obj = nullptr, vId = nullptr, vPath = nullptr, vTitle = nullptr;
    napi_create_object(env, &obj);
    napi_create_double(env, static_cast<double>(id), &vId);
    napi_create_string_utf8(env, reinterpret_cast<const char*>(pathBuf), pathLen, &vPath);
    napi_create_string_utf8(env, reinterpret_cast<const char*>(titleBuf), titleLen, &vTitle);
    napi_set_named_property(env, obj, "id", vId);
    napi_set_named_property(env, obj, "path", vPath);
    napi_set_named_property(env, obj, "title", vTitle);
    return obj;
}

napi_value NapiFinishPrint(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        double idVal = 0.0;
        int32_t status = 0;
        std::string errMsg;
        napi_get_value_double(env, args[0], &idVal);
        napi_get_value_int32(env, args[1], &status);
        ReadStringArg(env, args[2], errMsg);
        uint64_t id = idVal > 0.0 ? static_cast<uint64_t>(idVal) : 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_finish_print(id, status, errMsg.data(), errMsg.size());
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiPollWindowTitle(napi_env env, napi_callback_info info) {
    (void)info;
    uint8_t buf[1024];
    size_t len = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_window_title(buf, sizeof(buf), &len);
    }
    if (has == 0) {
        return MakeUndefined(env);
    }
    napi_value out = nullptr;
    napi_create_string_utf8(env, reinterpret_cast<const char*>(buf), len, &out);
    return out;
}

napi_value NapiPollWindowCmd(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t cmd = 0;
    int32_t arg = 0;
    int32_t has = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        has = rune_ohos_poll_window_cmd(&cmd, &arg);
    }
    if (has == 0) {
        return MakeUndefined(env);
    }
    napi_value obj = nullptr, vCmd = nullptr, vArg = nullptr;
    napi_create_object(env, &obj);
    napi_create_int32(env, cmd, &vCmd);
    napi_create_int32(env, arg, &vArg);
    napi_set_named_property(env, obj, "cmd", vCmd);
    napi_set_named_property(env, obj, "arg", vArg);
    return obj;
}

napi_value NapiSetWindowState(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2] = {nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 2) {
        bool fs = false;
        bool mx = false;
        napi_get_value_bool(env, args[0], &fs);
        napi_get_value_bool(env, args[1], &mx);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_set_window_state(fs ? 1 : 0, mx ? 1 : 0);
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiRequestClose(napi_env env, napi_callback_info info) {
    (void)info;
    int32_t allow = 1;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        allow = rune_ohos_request_close();
    }
    g_frameNeeded.store(true);
    RequestVSyncIfNeeded();
    napi_value out = nullptr;
    napi_get_boolean(env, allow != 0, &out);
    return out;
}

napi_value NapiDispatchDropHover(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        bool over = false;
        double x = 0.0, y = 0.0;
        napi_get_value_bool(env, args[0], &over);
        napi_get_value_double(env, args[1], &x);
        napi_get_value_double(env, args[2], &y);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_drop_hover(over ? 1 : 0, static_cast<float>(x), static_cast<float>(y));
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchDropFiles(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value args[3] = {nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 3) {
        std::string paths;
        double x = 0.0, y = 0.0;
        ReadStringArg(env, args[0], paths);
        napi_get_value_double(env, args[1], &x);
        napi_get_value_double(env, args[2], &y);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_drop_files(paths.data(), paths.size(), static_cast<float>(x), static_cast<float>(y));
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiDispatchPenHover(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value args[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    if (argc >= 5) {
        double pid = 0.0, x = 0.0, y = 0.0, tx = 0.0, ty = 0.0;
        napi_get_value_double(env, args[0], &pid);
        napi_get_value_double(env, args[1], &x);
        napi_get_value_double(env, args[2], &y);
        napi_get_value_double(env, args[3], &tx);
        napi_get_value_double(env, args[4], &ty);
        uint64_t pointerId = pid > 0.0 ? static_cast<uint64_t>(pid) : 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            rune_ohos_pen_hover(pointerId, static_cast<float>(x), static_cast<float>(y),
                                static_cast<float>(tx), static_cast<float>(ty));
        }
        g_frameNeeded.store(true);
        RequestVSyncIfNeeded();
    }
    return MakeUndefined(env);
}

napi_value NapiSetDeviceModel(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    std::string model;
    if (argc >= 1 && ReadStringArg(env, args[0], model)) {
        rune_ohos_set_device_model(model.data(), model.size());
    }
    return MakeUndefined(env);
}

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    OH_LOG_Print(LOG_APP, LOG_INFO, kLogDomain, kLogTag, "Init entry module");
    napi_property_descriptor desc[] = {
        Prop("start", NapiStart),
        Prop("setDensity", NapiSetDensity),
        Prop("setDeviceModel", NapiSetDeviceModel),
        Prop("onBackground", NapiOnBackground),
        Prop("onForeground", NapiOnForeground),
        Prop("shutdown", NapiShutdown),
        Prop("sendImeText", NapiSendImeText),
        Prop("setImeComposing", NapiSetImeComposing),
        Prop("deleteSurrounding", NapiDeleteSurrounding),
        Prop("setAppDirs", NapiSetAppDirs),
        Prop("finishIme", NapiFinishIme),
        Prop("cancelIme", NapiCancelIme),
        Prop("dispatchTouch", NapiDispatchTouch),
        Prop("dispatchMouse", NapiDispatchMouse),
        Prop("dispatchAxis", NapiDispatchAxis),
        Prop("dispatchKey", NapiDispatchKey),
        Prop("setFocus", NapiSetFocus),
        Prop("openFile", NapiOpenFile),
        Prop("answerFileDialog", NapiAnswerFileDialog),
        Prop("getCursor", NapiGetCursor),
        Prop("pollFileDialog", NapiPollFileDialog),
        Prop("setSurfaceOrigin", NapiSetSurfaceOrigin),
        Prop("setKeyboardInset", NapiSetKeyboardInset),
        Prop("setDarkMode", NapiSetDarkMode),
        Prop("bindSurface", NapiBindSurface),
        Prop("unbindSurface", NapiUnbindSurface),
        Prop("registerOcrHandler", NapiRegisterOcrHandler),
        Prop("completeOcr", NapiCompleteOcr),
        Prop("pollOpenUrl", NapiPollOpenUrl),
        Prop("pollOpenPath", NapiPollOpenPath),
        Prop("pollPrint", NapiPollPrint),
        Prop("finishPrint", NapiFinishPrint),
        Prop("pollWindowTitle", NapiPollWindowTitle),
        Prop("pollWindowCmd", NapiPollWindowCmd),
        Prop("setWindowState", NapiSetWindowState),
        Prop("requestClose", NapiRequestClose),
        Prop("dispatchDropHover", NapiDispatchDropHover),
        Prop("dispatchDropFiles", NapiDispatchDropFiles),
        Prop("dispatchPenHover", NapiDispatchPenHover),
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    if (g_vsync == nullptr) {
        g_vsync = OH_NativeVSync_Create(kVsyncName, static_cast<unsigned int>(std::strlen(kVsyncName)));
        if (g_vsync == nullptr) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, kLogDomain, kLogTag, "OH_NativeVSync_Create failed");
        }
    }

    uv_loop_t* loop = nullptr;
    if (napi_get_uv_event_loop(env, &loop) == napi_ok && loop != nullptr) {
        if (!g_frameAsyncInited) {
            if (uv_async_init(loop, &g_frameAsync, OnMainFrameAsync) == 0) {
                g_frameAsyncInited = true;
            }
        }
        if (!g_wakeAsyncInited) {
            if (uv_async_init(loop, &g_wakeAsync, OnWakeAsync) == 0) {
                g_wakeAsyncInited = true;
            }
        }
        if (!g_frameTimerInited) {
            if (uv_timer_init(loop, &g_frameTimer) == 0) {
                g_frameTimerInited = true;
            }
        }
        RuneImeBridge_InitUv(loop);
    }
    rune_ohos_set_wake_callback(reinterpret_cast<uintptr_t>(&OnRustWakeCallback));
    rune_ohos_set_clipboard_callbacks(reinterpret_cast<uintptr_t>(&ClipboardSetCB),
                                      reinterpret_cast<uintptr_t>(&ClipboardGetCB));
    rune_ohos_set_clipboard_image_callbacks(reinterpret_cast<uintptr_t>(&ClipboardSetImageCB),
                                            reinterpret_cast<uintptr_t>(&ClipboardGetImageCB));
    rune_ohos_set_ocr_callback(reinterpret_cast<uintptr_t>(&OhosOcrCB));

    BindNativeXComponent(env, exports);
    return exports;
}
EXTERN_C_END

} // namespace

void RuneHostPumpFrameNow() {
    g_frameNeeded.store(true);
    PumpFrameOnUi(0);
}

// Constant-initialized into .data so it is fully populated before any
// __attribute__((constructor)) runs (a function-return initializer would be
// dynamically initialized and could still be all-zero when registration runs).
static napi_module g_runeModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "entry",
    .nm_priv = nullptr,
    .reserved = {nullptr},
};

extern "C" __attribute__((constructor)) void RegisterRuneEntryModule(void) {
    napi_module_register(&g_runeModule);
}
