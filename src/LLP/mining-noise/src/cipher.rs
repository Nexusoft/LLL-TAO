use crate::{EncryptedPacketSizes as Sizes, KEY_BYTES};
use chacha20poly1305::aead::{inout::InOutBuf, AeadInOut};
use chacha20poly1305::{ChaCha20Poly1305, KeyInit, Nonce};
use snow::{types::Cipher, Error};

// RustCrypto wipes the stored key and per-record stream state with its zeroize feature.
#[derive(Default)]
pub(crate) struct MiningCipher(Option<ChaCha20Poly1305>);

fn nonce(counter: u64) -> Nonce {
    let mut bytes = Nonce::default();
    bytes[4..].copy_from_slice(&counter.to_le_bytes());
    bytes
}

impl Cipher for MiningCipher {
    fn name(&self) -> &'static str {
        "ChaChaPoly"
    }

    fn set(&mut self, key: &[u8; KEY_BYTES]) {
        self.0 = Some(ChaCha20Poly1305::new(key.into()));
    }

    fn encrypt(&self, counter: u64, authtext: &[u8], plaintext: &[u8], out: &mut [u8]) -> usize {
        let (ciphertext, tag) = out.split_at_mut(plaintext.len());
        let buffer = InOutBuf::new(plaintext, ciphertext).expect("same-length AEAD buffers");
        let written = self
            .0
            .as_ref()
            .expect("Snow sets the key before encrypting")
            .encrypt_inout_detached(&nonce(counter), authtext, buffer)
            .expect("Snow bounds message lengths");
        tag[..Sizes::TAG].copy_from_slice(&written);
        plaintext.len() + Sizes::TAG
    }

    fn decrypt(
        &self,
        counter: u64,
        authtext: &[u8],
        ciphertext: &[u8],
        out: &mut [u8],
    ) -> Result<usize, Error> {
        let (message, tag) = ciphertext
            .split_last_chunk::<{ Sizes::TAG }>()
            .ok_or(Error::Decrypt)?;
        let output = out.get_mut(..message.len()).ok_or(Error::Decrypt)?;
        let buffer = InOutBuf::new(message, output).map_err(|_| Error::Decrypt)?;
        self.0
            .as_ref()
            .ok_or(Error::Decrypt)?
            .decrypt_inout_detached(&nonce(counter), authtext, buffer, tag.into())
            .map_err(|_| Error::Decrypt)?;
        Ok(message.len())
    }
}
