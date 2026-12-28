//! HarmonyOS Core Vision Kit (`@kit.CoreVisionKit` `textRecognition`) OCR backend.
//!
//! Invokes a callback registered by the native NAPI bridge (`rune_ohos_set_ocr_callback`),
//! which posts the RGBA_8888 bitmap onto the ArkTS thread, calls `textRecognition.recognizeText`,
//! and returns a JSON payload `{ "blocks": [{ "lines": [{ "value": ..., "cornerPoints": [...], "words": [...] }] }] }`.

use std::ffi::c_void;
use std::sync::atomic::{AtomicUsize, Ordering};

use serde::Deserialize;

use crate::engine::{Engine, RawLine, RawWord};
use crate::types::{Point, Quad};
use crate::{CancelToken, ImageRef, OcrError, OcrOptions};

type DoneCb = extern "C" fn(ctx: *mut c_void, ok: i32, data: *const u8, len: usize);
type OhosOcrFn = extern "C" fn(
    rgba: *const u8,
    rgba_len: usize,
    width: u32,
    height: u32,
    detect_direction: i32,
    ctx: *mut c_void,
    on_done: DoneCb,
);

static OCR_CB: AtomicUsize = AtomicUsize::new(0);

/// Registers the native C/NAPI OCR bridge callback (`0` clears it).
pub fn set_ohos_ocr_callback(cb: usize) {
    OCR_CB.store(cb, Ordering::Release);
}

#[derive(Default)]
pub struct OhosVisionEngine;

impl OhosVisionEngine {
    pub fn new() -> Self {
        Self
    }
}

#[derive(Deserialize)]
struct ApiResult {
    #[serde(default)]
    blocks: Vec<ApiBlock>,
}

#[derive(Deserialize)]
struct ApiBlock {
    #[serde(default)]
    lines: Vec<ApiLine>,
}

#[derive(Deserialize)]
struct ApiLine {
    #[serde(default)]
    value: String,
    #[serde(rename = "cornerPoints", default)]
    corner_points: Vec<ApiPoint>,
    #[serde(default)]
    words: Vec<ApiWord>,
}

#[derive(Deserialize)]
struct ApiWord {
    #[serde(default)]
    value: String,
    #[serde(rename = "cornerPoints", default)]
    corner_points: Vec<ApiPoint>,
}

#[derive(Deserialize)]
struct ApiPoint {
    x: f32,
    y: f32,
}

fn quad_from_points(pts: &[ApiPoint], w: f32, h: f32) -> Quad {
    if pts.len() >= 4 {
        Quad([
            Point::new(pts[0].x, pts[0].y),
            Point::new(pts[1].x, pts[1].y),
            Point::new(pts[2].x, pts[2].y),
            Point::new(pts[3].x, pts[3].y),
        ])
    } else {
        Quad([
            Point::new(0.0, 0.0),
            Point::new(w, 0.0),
            Point::new(w, h),
            Point::new(0.0, h),
        ])
    }
}

fn split_line_into_words(text: &str, quad: Quad) -> Vec<RawWord> {
    let parts: Vec<&str> = text.split_whitespace().collect();
    if parts.is_empty() {
        return Vec::new();
    }
    let total_chars: usize = parts.iter().map(|s| s.chars().count().max(1)).sum();
    let [tl, tr, br, bl] = quad.0;
    let lerp = |a: Point, b: Point, t: f32| Point::new(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
    let mut cursor = 0usize;
    let mut out = Vec::with_capacity(parts.len());
    for part in parts {
        let len = part.chars().count().max(1);
        let t0 = cursor as f32 / total_chars as f32;
        let t1 = (cursor + len) as f32 / total_chars as f32;
        cursor += len;
        out.push(RawWord {
            text: part.to_owned(),
            quad: Quad([lerp(tl, tr, t0), lerp(tl, tr, t1), lerp(bl, br, t1), lerp(bl, br, t0)]),
            confidence: 0.95,
        });
    }
    out
}

impl Engine for OhosVisionEngine {
    fn id(&self) -> &str {
        "ohos-vision"
    }

    fn name(&self) -> String {
        "ohos-vision:CoreVisionKit".into()
    }

    fn version(&self) -> String {
        "harmonyos".into()
    }

    fn supports(&self, _languages: &[String]) -> bool {
        true
    }

    fn recognize(&self, image: ImageRef<'_>, options: &OcrOptions, cancel: &CancelToken) -> Result<Vec<RawLine>, OcrError> {
        cancel.check()?;
        let ptr = OCR_CB.load(Ordering::Acquire);
        if ptr == 0 {
            return Err(OcrError::NoEngine("CoreVisionKit callback not registered".into()));
        }
        let (w, h) = (image.width(), image.height());
        let mut rgba = Vec::with_capacity((w as usize) * (h as usize) * 4);
        for y in 0..h {
            for x in 0..w {
                let [r, g, b] = image.rgb(x, y);
                rgba.extend_from_slice(&[r, g, b, 255]);
            }
        }
        cancel.check()?;

        struct ResultBuf {
            ok: bool,
            bytes: Vec<u8>,
        }
        extern "C" fn on_done(ctx: *mut c_void, ok: i32, data: *const u8, len: usize) {
            if ctx.is_null() {
                return;
            }
            // SAFETY: `ctx` points to our local `ResultBuf` alive during the synchronous bridge call.
            unsafe {
                let slot = &mut *(ctx as *mut ResultBuf);
                slot.ok = ok != 0;
                slot.bytes.clear();
                if !data.is_null() && len > 0 {
                    slot.bytes.extend_from_slice(std::slice::from_raw_parts(data, len));
                }
            }
        }

        let mut res = ResultBuf { ok: false, bytes: Vec::new() };
        // SAFETY: registered from C++ as `OhosOcrFn`.
        let f: OhosOcrFn = unsafe { std::mem::transmute(ptr) };
        let detect_dir = i32::from(options.detect_orientation);
        f(rgba.as_ptr(), rgba.len(), w, h, detect_dir, (&mut res as *mut ResultBuf).cast(), on_done);
        cancel.check()?;

        let payload = String::from_utf8_lossy(&res.bytes);
        if !res.ok {
            return Err(OcrError::Platform(if payload.is_empty() {
                "CoreVisionKit recognition failed".into()
            } else {
                payload.into_owned()
            }));
        }
        if payload.trim().is_empty() {
            return Ok(Vec::new());
        }
        let parsed: ApiResult = serde_json::from_str(&payload)
            .map_err(|e| OcrError::Platform(format!("invalid CoreVisionKit JSON: {e}")))?;

        let mut lines = Vec::new();
        for block in parsed.blocks {
            for line in block.lines {
                if line.value.trim().is_empty() {
                    continue;
                }
                let lq = quad_from_points(&line.corner_points, w as f32, h as f32);
                let mut words = Vec::new();
                for word in line.words {
                    if word.value.trim().is_empty() {
                        continue;
                    }
                    let wq = if word.corner_points.len() >= 4 {
                        quad_from_points(&word.corner_points, w as f32, h as f32)
                    } else {
                        lq
                    };
                    words.push(RawWord { text: word.value, quad: wq, confidence: 0.95 });
                }
                if words.is_empty() {
                    words = split_line_into_words(&line.value, lq);
                }
                if !words.is_empty() {
                    lines.push(RawLine { quad: lq, confidence: 0.95, words });
                }
            }
        }
        Ok(lines)
    }
}
