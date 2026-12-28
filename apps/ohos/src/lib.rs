//! OpenHarmony / HarmonyOS NEXT cdylib entrypoint hosting the real Darkline desktop app.

reader_desktop::rune::rune_ohos_main!(reader_desktop::run);

#[cfg(target_env = "ohos")]
pub use reader_desktop::print::ohos::{rune_ohos_finish_print, rune_ohos_poll_print};

/// Registers the native CoreVisionKit OCR callback (`0` clears it).
#[cfg(target_env = "ohos")]
#[unsafe(no_mangle)]
pub extern "C" fn rune_ohos_set_ocr_callback(cb: usize) {
    reader_ocr::ohos::set_ohos_ocr_callback(cb);
}
