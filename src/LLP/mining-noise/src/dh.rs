use crate::{cipher::MiningCipher, KEY_BYTES};
use curve25519_dalek::montgomery::MontgomeryPoint;
use snow::params::{CipherChoice, DHChoice, HashChoice};
use snow::resolvers::{CryptoResolver, DefaultResolver};
use snow::types::{Cipher, Dh, Hash, Random};
use snow::Error;
use subtle::ConstantTimeEq;
use zeroize::{Zeroize, Zeroizing};

pub(crate) struct MiningResolver;

impl CryptoResolver for MiningResolver {
    fn resolve_rng(&self) -> Option<Box<dyn Random>> {
        DefaultResolver.resolve_rng()
    }

    fn resolve_dh(&self, choice: &DHChoice) -> Option<Box<dyn Dh>> {
        match choice {
            DHChoice::Curve25519 => Some(Box::<X25519>::default()),
            _ => None,
        }
    }

    fn resolve_hash(&self, choice: &HashChoice) -> Option<Box<dyn Hash>> {
        DefaultResolver.resolve_hash(choice)
    }

    fn resolve_cipher(&self, choice: &CipherChoice) -> Option<Box<dyn Cipher>> {
        match choice {
            CipherChoice::ChaChaPoly => Some(Box::<MiningCipher>::default()),
            _ => None,
        }
    }
}

pub(crate) fn clamps_to_zero_seed(seed: &[u8; KEY_BYTES]) -> bool {
    // Ignore the five bits X25519 overwrites before doing scalar multiplication.
    let middle = &seed[1..KEY_BYTES - 1];
    bool::from(
        (seed[0] & 0xf8).ct_eq(&0)
            & middle.ct_eq(&[0; KEY_BYTES - 2])
            & (seed[KEY_BYTES - 1] & 0x3f).ct_eq(&0),
    )
}

pub(crate) fn public_key(private: &[u8; KEY_BYTES]) -> [u8; KEY_BYTES] {
    MontgomeryPoint::mul_base_clamped(*private).to_bytes()
}

#[derive(Default)]
struct X25519 {
    private: Zeroizing<[u8; KEY_BYTES]>,
    public: [u8; KEY_BYTES],
}

impl Dh for X25519 {
    fn name(&self) -> &'static str {
        "25519"
    }

    fn pub_len(&self) -> usize {
        KEY_BYTES
    }

    fn priv_len(&self) -> usize {
        KEY_BYTES
    }

    fn set(&mut self, private: &[u8]) {
        self.private.copy_from_slice(private);
        self.public = public_key(&self.private);
    }

    fn generate(&mut self, rng: &mut dyn Random) -> Result<(), Error> {
        if let Err(error) = rng.try_fill_bytes(self.private.as_mut()) {
            self.private.zeroize();
            return Err(error);
        }
        if clamps_to_zero_seed(&self.private) {
            self.private.zeroize();
            return Err(Error::Rng);
        }
        self.public = public_key(&self.private);
        Ok(())
    }

    fn pubkey(&self) -> &[u8] {
        &self.public
    }

    fn privkey(&self) -> &[u8] {
        self.private.as_ref()
    }

    fn dh(&self, public: &[u8], out: &mut [u8]) -> Result<(), Error> {
        // Snow passes padded buffers. Check the result, not the public-key
        // encoding: X25519 also accepts non-canonical encodings.
        let public = public.get(..KEY_BYTES).ok_or(Error::Dh)?;
        let out = out.get_mut(..KEY_BYTES).ok_or(Error::Dh)?;
        let shared = Zeroizing::new(
            MontgomeryPoint(public.try_into().map_err(|_| Error::Dh)?)
                .mul_clamped(*self.private)
                .to_bytes(),
        );
        if bool::from(shared.ct_eq(&[0; KEY_BYTES])) {
            return Err(Error::Dh);
        }
        out.copy_from_slice(shared.as_ref());
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resolver_rejects_non_contributory_x25519_inputs() {
        let mut static_key = MiningResolver.resolve_dh(&DHChoice::Curve25519).unwrap();
        static_key.set(&[0x42; KEY_BYTES]);
        let mut ephemeral_key = MiningResolver.resolve_dh(&DHChoice::Curve25519).unwrap();
        ephemeral_key
            .generate(MiningResolver.resolve_rng().unwrap().as_mut())
            .unwrap();

        let mut one = [0; KEY_BYTES];
        one[0] = 1;
        let mut high_bit_zero = [0; KEY_BYTES];
        high_bit_zero[KEY_BYTES - 1] = 0x80;
        let mut field_modulus = [0xff; KEY_BYTES];
        field_modulus[0] = 0xed;
        field_modulus[KEY_BYTES - 1] = 0x7f;

        for dh in [static_key, ephemeral_key] {
            for public in [[0; KEY_BYTES], one, high_bit_zero, field_modulus] {
                let mut out = [0xa5; KEY_BYTES];
                assert!(matches!(dh.dh(&public, &mut out), Err(Error::Dh)));
                assert_eq!(out, [0xa5; KEY_BYTES]);
            }
        }
    }
}
