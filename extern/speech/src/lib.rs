//! The C interface of `openmw_speech.h`.

mod clone;
mod model;
mod text;
pub mod tokens;

pub use clone::make_voice;
pub use model::Speaker;
use std::ffi::{CStr, c_char, c_int, c_void};
use std::panic::{AssertUnwindSafe, catch_unwind};

/// Runs `f`, writing what went wrong to `error`, cut to `size` with its closing zero.
fn guard<T>(error: *mut c_char, size: usize, f: impl FnOnce() -> anyhow::Result<T>) -> Option<T> {
    let message = match catch_unwind(AssertUnwindSafe(f)) {
        Ok(Ok(value)) => return Some(value),
        Ok(Err(e)) => format!("{e:#}"),
        Err(_) => "internal error".to_string(),
    };
    if !error.is_null() && size > 0 {
        let length = message.len().min(size - 1);
        // SAFETY: the caller gives `size` writable bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(message.as_ptr(), error.cast(), length);
            *error.add(length) = 0;
        }
    }
    None
}

/// SAFETY: `text` must be a string closed by a zero.
unsafe fn string<'a>(text: *const c_char) -> anyhow::Result<&'a str> {
    Ok(unsafe { CStr::from_ptr(text) }.to_str()?)
}

/// # Safety
/// `directory` is a closed string, `error` has room for `size` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_open(
    directory: *const c_char,
    error: *mut c_char,
    size: usize,
) -> *mut Speaker {
    guard(error, size, || Speaker::open(unsafe { string(directory) }?.as_ref()))
        .map_or(std::ptr::null_mut(), |speaker| Box::into_raw(Box::new(speaker)))
}

/// # Safety
/// `speaker` comes from `openmw_speech_open` and is not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_close(speaker: *mut Speaker) {
    if !speaker.is_null() {
        drop(unsafe { Box::from_raw(speaker) });
    }
}

/// # Safety
/// `speaker` comes from `openmw_speech_open`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_sample_rate(speaker: *const Speaker) -> c_int {
    unsafe { &*speaker }.sample_rate() as c_int
}

/// # Safety
/// `speaker` comes from `openmw_speech_open`, `voice` is a closed string, `data` has `length` bytes and `error` room for
/// `size`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_add_voice(
    speaker: *const Speaker,
    voice: *const c_char,
    data: *const u8,
    length: usize,
    error: *mut c_char,
    size: usize,
) -> c_int {
    guard(error, size, || unsafe {
        (&*speaker).add_voice(string(voice)?, std::slice::from_raw_parts(data, length))
    })
    .is_some() as c_int
}

struct User(*mut c_void);
// SAFETY: the interface says that the sink is called from another thread.
unsafe impl Send for User {}

/// # Safety
/// `speaker` comes from `openmw_speech_open`, `voice` and `text` are closed strings, `error` has room for `size`
/// bytes, and `sink` may be called with `user` from another thread until this returns.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_say(
    speaker: *const Speaker,
    voice: *const c_char,
    text: *const c_char,
    seed: u64,
    sink: extern "C" fn(*mut c_void, *const f32, usize) -> c_int,
    user: *mut c_void,
    error: *mut c_char,
    size: usize,
) -> c_int {
    let user = User(user);
    guard(error, size, || {
        let user = &user;
        let user = User(user.0);
        let (voice, text) = unsafe { (string(voice)?, string(text)?) };
        unsafe { &*speaker }.say(voice, text, seed, &mut move |sound: &[f32]| {
            let user = &user;
            sink(user.0, sound.as_ptr(), sound.len()) != 0
        })
    })
    .is_some() as c_int
}

/// # Safety
/// `directory` and `weights` are closed strings, `samples` has `count` values, `loudness` takes one, `error` has room
/// for `size` bytes, and `sink` is called with `user` before this returns.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn openmw_speech_make_voice(
    directory: *const c_char,
    weights: *const c_char,
    samples: *const f32,
    count: usize,
    rate: c_int,
    sink: extern "C" fn(*mut c_void, *const u8, usize),
    user: *mut c_void,
    loudness: *mut f32,
    error: *mut c_char,
    size: usize,
) -> c_int {
    guard(error, size, || {
        let (directory, weights) = unsafe { (string(directory)?, string(weights)?) };
        let samples = unsafe { std::slice::from_raw_parts(samples, count) };
        let (voice, loud) = make_voice(directory.as_ref(), weights.as_ref(), samples, rate.max(0) as usize)?;
        unsafe { *loudness = loud };
        sink(user, voice.as_ptr(), voice.len());
        Ok(())
    })
    .is_some() as c_int
}
