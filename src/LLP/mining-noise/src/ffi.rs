#![deny(unsafe_op_in_unsafe_fn)]

use crate::{EncryptedPacketSizes as Sizes, Error, Lane, MiningNoise, ServerIdentity, KEY_BYTES};
use std::ffi::{c_char, CStr};
use std::path::Path;

const ARGUMENT: i32 = -1;

fn status(error: Error) -> i32 {
    match error {
        Error::State => -2,
        Error::RecordSize => -3,
        Error::IdentityMismatch => -4,
        Error::Crypto => -5,
        Error::Storage => -6,
    }
}

fn lane(value: u8) -> Option<Lane> {
    match value {
        1 => Some(Lane::Legacy),
        2 => Some(Lane::Stateless),
        _ => None,
    }
}

unsafe fn path<'a>(value: *const c_char) -> Option<&'a Path> {
    if value.is_null() {
        return None;
    }
    let value = unsafe { CStr::from_ptr(value) }.to_str().ok()?;
    if value.is_empty() {
        return None;
    }
    Some(Path::new(value))
}

unsafe fn create(out: *mut *mut MiningNoise, session: Result<MiningNoise, Error>) -> i32 {
    match session {
        Ok(session) => {
            unsafe { out.write(Box::into_raw(Box::new(session))) };
            0
        }
        Err(err) => status(err),
    }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_client(value: u8, out: *mut *mut MiningNoise) -> i32 {
    if out.is_null() {
        return ARGUMENT;
    }
    unsafe { out.write(std::ptr::null_mut()) };
    let Some(lane) = lane(value) else {
        return ARGUMENT;
    };
    unsafe { create(out, MiningNoise::client(lane)) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_identity_load(
    key_file: *const c_char,
    out: *mut *mut ServerIdentity,
) -> i32 {
    if out.is_null() {
        return ARGUMENT;
    }
    unsafe { out.write(std::ptr::null_mut()) };
    let Some(path) = (unsafe { path(key_file) }) else {
        return ARGUMENT;
    };
    match ServerIdentity::load_or_create(path) {
        Ok(identity) => {
            unsafe { out.write(Box::into_raw(Box::new(identity))) };
            0
        }
        Err(err) => status(err),
    }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_identity_public_key(
    identity: *const ServerIdentity,
    out: *mut [u8; KEY_BYTES],
) -> i32 {
    let (Some(identity), false) = (unsafe { identity.as_ref() }, out.is_null()) else {
        return ARGUMENT;
    };
    unsafe { copy(Ok(*identity.public_key()), out) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_identity_free(identity: *mut ServerIdentity) {
    if !identity.is_null() {
        drop(unsafe { Box::from_raw(identity) });
    }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_server_from_identity(
    value: u8,
    identity: *const ServerIdentity,
    out: *mut *mut MiningNoise,
) -> i32 {
    if out.is_null() {
        return ARGUMENT;
    }
    unsafe { out.write(std::ptr::null_mut()) };
    let (Some(lane), Some(identity)) = (lane(value), unsafe { identity.as_ref() }) else {
        return ARGUMENT;
    };
    unsafe { create(out, MiningNoise::server(lane, identity)) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_free(noise: *mut MiningNoise) {
    if !noise.is_null() {
        drop(unsafe { Box::from_raw(noise) });
    }
}

unsafe fn copy<const N: usize>(result: Result<[u8; N], Error>, out: *mut [u8; N]) -> i32 {
    match result {
        Ok(bytes) => {
            unsafe { out.write(bytes) };
            N as i32
        }
        Err(err) => status(err),
    }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_client_hello(
    noise: *mut MiningNoise,
    out: *mut [u8; Sizes::CLIENT_HELLO],
) -> i32 {
    let Some(noise) = (unsafe { noise.as_mut() }).filter(|_| !out.is_null()) else {
        return ARGUMENT;
    };
    unsafe { copy(noise.client_hello(), out) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_server_hello(
    noise: *mut MiningNoise,
    hello: *const [u8; Sizes::CLIENT_HELLO],
    out: *mut [u8; Sizes::SERVER_HELLO],
) -> i32 {
    let (Some(noise), Some(hello), false) = (
        unsafe { noise.as_mut() },
        unsafe { hello.as_ref() },
        out.is_null(),
    ) else {
        return ARGUMENT;
    };
    unsafe { copy(noise.server_hello(hello), out) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_client_finish(
    noise: *mut MiningNoise,
    hello: *const [u8; Sizes::SERVER_HELLO],
    out: *mut [u8; KEY_BYTES],
) -> i32 {
    let (Some(noise), Some(hello), false) = (
        unsafe { noise.as_mut() },
        unsafe { hello.as_ref() },
        out.is_null(),
    ) else {
        return ARGUMENT;
    };
    unsafe { copy(noise.client_finish(hello), out) }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_client_pin(
    noise: *mut MiningNoise,
    pin_file: *const c_char,
    required: *const [u8; KEY_BYTES],
) -> i32 {
    let (Some(noise), Some(path)) = (unsafe { noise.as_mut() }, unsafe { path(pin_file) }) else {
        return ARGUMENT;
    };
    noise
        .pin_server(path, unsafe { required.as_ref() })
        .map(i32::from)
        .unwrap_or_else(status)
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_record_size(prefix: *const [u8; Sizes::PREFIX]) -> i32 {
    let Some(prefix) = (unsafe { prefix.as_ref() }) else {
        return ARGUMENT;
    };
    Sizes::record_size(*prefix)
        .map(|n| n as i32)
        .unwrap_or_else(status)
}

type RecordOperation = fn(&mut MiningNoise, &[u8], &mut [u8]) -> Result<usize, Error>;

unsafe fn transform(
    noise: *mut MiningNoise,
    data: *const u8,
    size: usize,
    out: *mut u8,
    capacity: usize,
    output_bound: usize,
    operation: RecordOperation,
) -> i32 {
    let Some(noise) = (unsafe { noise.as_mut() }) else {
        return ARGUMENT;
    };
    if data.is_null() || out.is_null() || size > isize::MAX as usize {
        return ARGUMENT;
    }
    let capacity = capacity.min(output_bound);
    let data = unsafe { std::slice::from_raw_parts(data, size) };
    unsafe { out.write_bytes(0, capacity) };
    let out = unsafe { std::slice::from_raw_parts_mut(out, capacity) };
    operation(noise, data, out)
        .map(|n| n as i32)
        .unwrap_or_else(status)
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_seal(
    noise: *mut MiningNoise,
    data: *const u8,
    size: usize,
    out: *mut u8,
    capacity: usize,
) -> i32 {
    let output_bound = if (1..=Sizes::MAX_PLAINTEXT).contains(&size) {
        size + Sizes::OVERHEAD
    } else {
        0
    };
    unsafe {
        transform(
            noise,
            data,
            size,
            out,
            capacity,
            output_bound,
            MiningNoise::seal,
        )
    }
}

#[no_mangle]
pub unsafe extern "C" fn nexus_mining_noise_open(
    noise: *mut MiningNoise,
    data: *const u8,
    size: usize,
    out: *mut u8,
    capacity: usize,
) -> i32 {
    let output_bound = if size <= Sizes::MAX_RECORD {
        size.saturating_sub(Sizes::OVERHEAD)
    } else {
        0
    };
    unsafe {
        transform(
            noise,
            data,
            size,
            out,
            capacity,
            output_bound,
            MiningNoise::open,
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ffi_record_operations_leave_unused_output_untouched() {
        let dir = tempfile::tempdir().unwrap();
        let identity = ServerIdentity::load_or_create(&dir.path().join("node.key")).unwrap();
        let mut sender = MiningNoise::client(Lane::Legacy).unwrap();
        let mut receiver = MiningNoise::server(Lane::Legacy, &identity).unwrap();
        let client_hello = sender.client_hello().unwrap();
        let server_hello = receiver.server_hello(&client_hello).unwrap();
        let key = sender.client_finish(&server_hello).unwrap();
        sender.trust_server(&key).unwrap();

        let payload = b"LL";
        let mut record = [0xa5; Sizes::MAX_RECORD];
        let n = unsafe {
            nexus_mining_noise_seal(
                &mut sender,
                payload.as_ptr(),
                payload.len(),
                record.as_mut_ptr(),
                record.len(),
            )
        };
        assert_eq!(n, (payload.len() + Sizes::OVERHEAD) as i32);
        assert!(record[n as usize..].iter().all(|&byte| byte == 0xa5));

        let mut plain = [0xa5; Sizes::MAX_PLAINTEXT];
        let mut open = |plain: &mut [u8]| unsafe {
            nexus_mining_noise_open(
                &mut receiver,
                record.as_ptr(),
                n as usize,
                plain.as_mut_ptr(),
                plain.len(),
            )
        };
        assert_eq!(open(&mut plain), payload.len() as i32);
        assert_eq!(&plain[..payload.len()], payload);
        assert!(plain[payload.len()..].iter().all(|&byte| byte == 0xa5));

        assert_eq!(open(&mut plain), status(Error::Crypto));
        assert_eq!(&plain[..payload.len()], &[0; 2]);
        assert!(plain[payload.len()..].iter().all(|&byte| byte == 0xa5));
    }
}
