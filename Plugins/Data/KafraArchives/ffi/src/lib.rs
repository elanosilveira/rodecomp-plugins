//! The C interface KafraArchives' C++ calls: open a `.kafra`, look a file up, rebuild it into a caller's buffer.
//! Paths are UTF-8 with any slash and case (the crate normalizes them).

use kafra::{Kafra, Transform};
use std::slice;

fn text<'a>(data: *const u8, length: usize) -> Option<&'a str> {
    if data.is_null() {
        return None;
    }
    // SAFETY: the caller passes `length` readable bytes.
    std::str::from_utf8(unsafe { slice::from_raw_parts(data, length) }).ok()
}

/// Opens the `.kafra` at `path`. On failure returns null and writes why (NUL-terminated, truncated) to `error`.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_open(path: *const u8, length: usize, error: *mut u8, capacity: usize) -> *mut Kafra {
    let result = match text(path, length) {
        Some(path) => Kafra::open(path).map_err(|e| e.to_string()),
        None => Err("the path is not UTF-8".to_owned()),
    };
    match result {
        Ok(archive) => Box::into_raw(Box::new(archive)),
        Err(message) => {
            if !error.is_null() && capacity > 0 {
                let count = message.len().min(capacity - 1);
                // SAFETY: the caller passes `capacity` writable bytes.
                unsafe {
                    std::ptr::copy_nonoverlapping(message.as_ptr(), error, count);
                    *error.add(count) = 0;
                }
            }
            std::ptr::null_mut()
        }
    }
}

/// Closes an archive from `kafra_open`.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_close(archive: *mut Kafra) {
    if !archive.is_null() {
        // SAFETY: from `kafra_open`, closed once.
        drop(unsafe { Box::from_raw(archive) });
    }
}

/// How many files the archive holds.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_count(archive: *const Kafra) -> u32 {
    // SAFETY: from `kafra_open`.
    unsafe { &*archive }.len() as u32
}

/// The stored size of the archive's largest sealed entry, 0 if it has none.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_largest_sealed(archive: *const Kafra) -> u32 {
    // SAFETY: from `kafra_open`.
    unsafe { &*archive }.entries().filter(|(_, info)| info.transform == Transform::Sealed).map(|(_, info)| info.stored_size).max().unwrap_or(0)
}

/// What `kafra_find` says about a file.
#[repr(C)]
pub struct KafraEntry {
    /// The size of the file it gives back.
    size: u32,
    /// Its data's size as stored: a sealed entry's GRF data.
    stored_size: u32,
    /// A sealed entry's flags in the GRF; 0 for a file kafra rebuilds.
    sealed_flags: u8,
}

/// Whether the archive holds `path`; if so, fills `entry`.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_find(archive: *const Kafra, path: *const u8, length: usize, entry: *mut KafraEntry) -> bool {
    // SAFETY: from `kafra_open`.
    let archive = unsafe { &*archive };
    let Some(info) = text(path, length).and_then(|path| archive.entry(path)) else {
        return false;
    };
    if !entry.is_null() {
        let sealed_flags = if info.transform == Transform::Sealed { info.flags } else { 0 };
        // SAFETY: the caller passes a writable KafraEntry.
        unsafe { *entry = KafraEntry { size: info.size, stored_size: info.stored_size, sealed_flags } };
    }
    true
}

/// Copies `data` into `buffer` (`capacity` bytes) and its size to `size`, or says why not in `error`.
fn give(result: Result<Vec<u8>, String>, buffer: *mut u8, capacity: usize, size: *mut u32, error: *mut u8, error_capacity: usize) -> bool {
    let message = match result {
        Ok(data) if data.len() <= capacity => {
            // SAFETY: the caller passes `capacity` writable bytes and a writable u32.
            unsafe {
                std::ptr::copy_nonoverlapping(data.as_ptr(), buffer, data.len());
                *size = data.len() as u32;
            }
            return true;
        }
        Ok(data) => format!("{} bytes, {} expected", data.len(), capacity),
        Err(message) => message,
    };
    if !error.is_null() && error_capacity > 0 {
        let count = message.len().min(error_capacity - 1);
        // SAFETY: the caller passes `error_capacity` writable bytes.
        unsafe {
            std::ptr::copy_nonoverlapping(message.as_ptr(), error, count);
            *error.add(count) = 0;
        }
    }
    false
}

/// A sealed entry's GRF data into `buffer` (`capacity` bytes), its size to `size`.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_read_sealed(archive: *const Kafra, path: *const u8, length: usize, buffer: *mut u8, capacity: usize,
                                    size: *mut u32, error: *mut u8, error_capacity: usize) -> bool {
    // SAFETY: from `kafra_open`.
    let archive = unsafe { &*archive };
    let result = match text(path, length) {
        Some(path) => archive.read_stored(path).map_err(|e| e.to_string()),
        None => Err("the path is not UTF-8".to_owned()),
    };
    give(result, buffer, capacity, size, error, error_capacity)
}

/// The GRF's auxiliary block into `buffer` (`capacity` bytes, may be 0); returns its size, 0 for none.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_auxiliary(archive: *const Kafra, buffer: *mut u8, capacity: usize) -> u32 {
    // SAFETY: from `kafra_open`.
    let Ok(Some(data)) = unsafe { &*archive }.auxiliary() else { return 0 };
    if data.len() <= capacity {
        // SAFETY: the caller passes `capacity` writable bytes.
        unsafe { std::ptr::copy_nonoverlapping(data.as_ptr(), buffer, data.len()) };
    }
    data.len() as u32
}

/// Rebuilds `path` into `buffer` (`capacity` bytes) and writes its size to `size`. False when the file is missing,
/// doesn't decode or doesn't fit; then `error` (NUL-terminated, truncated) says why.
#[unsafe(no_mangle)]
pub extern "C" fn kafra_read(archive: *const Kafra, path: *const u8, length: usize, buffer: *mut u8, capacity: usize,
                             size: *mut u32, error: *mut u8, error_capacity: usize) -> bool {
    // SAFETY: from `kafra_open`.
    let archive = unsafe { &*archive };
    let result = match text(path, length) {
        Some(path) => archive.read(path).map_err(|e| e.to_string()),
        None => Err("the path is not UTF-8".to_owned()),
    };
    give(result, buffer, capacity, size, error, error_capacity)
}
