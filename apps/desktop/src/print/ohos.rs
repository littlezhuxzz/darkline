//! HarmonyOS system printing bridge (`@kit.BasicServicesKit` `print.print`).
//!
//! Spools the print-ready PDF into the app's private print job directory on a background worker,
//! queues `(id, path, title)` for ArkTS to poll via `rune_ohos_poll_print`, and cleans up the
//! spooled file once ArkTS reports completion via `rune_ohos_finish_print`.

#![allow(unsafe_code)]

use super::{Event, Events, Failure, Handoff, Job, PrintPath};
use reader_ops::print::PrintOptions;
use std::collections::{HashMap, VecDeque};
use std::ffi::c_char;
use std::path::PathBuf;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{LazyLock, Mutex};

struct PendingJob {
    handoff: Handoff,
    events: Events,
    source_path: PathBuf,
}

static NEXT_ID: AtomicU64 = AtomicU64::new(1);
static QUEUE: LazyLock<Mutex<VecDeque<(u64, String, String)>>> =
    LazyLock::new(|| Mutex::new(VecDeque::new()));
static ACTIVE: LazyLock<Mutex<HashMap<u64, PendingJob>>> =
    LazyLock::new(|| Mutex::new(HashMap::new()));

pub struct OhosPrint;

impl PrintPath for OhosPrint {
    fn print(&self, job: Job, _window: Option<&rune::WindowHandle>, events: Events) {
        let _ = std::thread::Builder::new().name("print-ohos".into()).spawn(move || {
            let n = job.doc.page_count();
            let pages = if !job.selected.is_empty() {
                job.selected.clone()
            } else {
                (0..n).collect()
            };
            let opts = PrintOptions {
                pages,
                markups: true,
                sheet: None,
                as_image: None,
                drawn_by_us: false,
            };
            match super::prepare(&job.doc, &opts) {
                Ok(handoff) => {
                    let id = NEXT_ID.fetch_add(1, Ordering::Relaxed);
                    let spool_path = handoff.path().to_string_lossy().into_owned();
                    let title = job.title.clone();
                    if let Ok(mut active) = ACTIVE.lock() {
                        active.insert(
                            id,
                            PendingJob {
                                handoff,
                                events,
                                source_path: job.path,
                            },
                        );
                    }
                    if let Ok(mut q) = QUEUE.lock() {
                        q.push_back((id, spool_path, title));
                    }
                    rune::__ohos::wake();
                }
                Err(err) => {
                    events.send(Event::Failed(Failure::new(
                        reader_i18n::t::print_failed(),
                        err,
                        &job.path,
                    )));
                }
            }
        });
    }
}

unsafe fn copy_out(src: &str, buf: *mut u8, cap: usize, out_len: *mut usize) {
    let n = src.len().min(cap);
    unsafe {
        if !buf.is_null() && n > 0 {
            std::ptr::copy_nonoverlapping(src.as_ptr(), buf, n);
        }
        if !out_len.is_null() {
            *out_len = n;
        }
    }
}

/// Polls one spooled HarmonyOS print job. Returns `1` if a job was written to the output buffers.
///
/// # Safety
/// Output pointers must be valid writable memory on the ArkUI UI thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rune_ohos_poll_print(
    out_id: *mut u64,
    path_buf: *mut u8,
    path_cap: usize,
    path_len: *mut usize,
    title_buf: *mut u8,
    title_cap: usize,
    title_len: *mut usize,
) -> i32 {
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let Some((id, path, title)) = QUEUE.lock().ok().and_then(|mut q| q.pop_front()) else {
            return 0;
        };
        unsafe {
            if !out_id.is_null() {
                *out_id = id;
            }
            copy_out(&path, path_buf, path_cap, path_len);
            copy_out(&title, title_buf, title_cap, title_len);
        }
        1
    }))
    .unwrap_or(0)
}

/// Marks a spooled HarmonyOS print job finished (`status == 0` done/cancelled, otherwise error).
///
/// # Safety
/// `err_utf8` must be null or point to `err_len` readable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn rune_ohos_finish_print(
    id: u64,
    status: i32,
    err_utf8: *const c_char,
    err_len: usize,
) {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let Some(job) = ACTIVE.lock().ok().and_then(|mut m| m.remove(&id)) else {
            return;
        };
        job.handoff.done();
        if status == 0 {
            job.events.send(Event::Done);
        } else {
            let msg = if !err_utf8.is_null() && err_len > 0 {
                // SAFETY: caller guarantees `err_utf8` points to `err_len` readable bytes.
                let bytes = unsafe { std::slice::from_raw_parts(err_utf8.cast::<u8>(), err_len) };
                String::from_utf8_lossy(bytes).into_owned()
            } else {
                "print job failed".into()
            };
            job.events.send(Event::Failed(Failure::new(
                reader_i18n::t::print_failed(),
                msg,
                &job.source_path,
            )));
        }
        rune::__ohos::wake();
    }));
}
