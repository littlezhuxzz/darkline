//! OpenHarmony / HarmonyOS NEXT cdylib entrypoint hosting the real Darkline desktop app.

reader_desktop::rune::rune_ohos_main!(reader_desktop::run);

/// Selects the CPU page renderer on emulators, whose Vulkan express layer cannot bind
/// off-screen images. Must be called before `rune_ohos_start` builds the app.
#[cfg(target_env = "ohos")]
#[unsafe(no_mangle)]
pub extern "C" fn rune_ohos_set_device_model(model: *const u8, len: usize) {
    if model.is_null() || len == 0 {
        return;
    }
    // SAFETY: caller passes `len` readable bytes from the NAPI string.
    let bytes = unsafe { std::slice::from_raw_parts(model, len) };
    let text = String::from_utf8_lossy(bytes);
    if text.to_ascii_lowercase().contains("emulator") {
        // SAFETY: called on the ArkUI thread before the app runtime starts and before any
        // worker threads read the environment.
        unsafe { std::env::set_var("READER_GPU", "0") };
    }
}

#[cfg(target_env = "ohos")]
pub use reader_desktop::print::ohos::{rune_ohos_finish_print, rune_ohos_poll_print};

/// Registers the native CoreVisionKit OCR callback (`0` clears it).
#[cfg(target_env = "ohos")]
#[unsafe(no_mangle)]
pub extern "C" fn rune_ohos_set_ocr_callback(cb: usize) {
    reader_ocr::ohos::set_ohos_ocr_callback(cb);
}
