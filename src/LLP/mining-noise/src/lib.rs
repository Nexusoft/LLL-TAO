mod cipher;
mod credentials;
mod dh;
mod ffi;

pub use credentials::{verify_or_pin_server, ServerIdentity};
use snow::{Builder, HandshakeState, TransportState};
use std::path::Path;
use subtle::ConstantTimeEq;

const PATTERN: &str = "Noise_NX_25519_ChaChaPoly_SHA256";
const PROLOGUE: &[u8] = b"Nexus Mining Noise v1";
pub const KEY_BYTES: usize = 32;

#[derive(Clone, Copy)]
#[repr(u8)]
pub enum Lane {
    Legacy = 1,
    Stateless = 2,
}

#[derive(Debug, PartialEq, Eq)]
pub enum Error {
    State,
    RecordSize,
    IdentityMismatch,
    Crypto,
    Storage,
}

impl From<snow::Error> for Error {
    fn from(_: snow::Error) -> Self {
        Self::Crypto
    }
}

/// Transport record dimensions, independent of the inner LLP packet format.
pub struct EncryptedPacketSizes;

impl EncryptedPacketSizes {
    pub const PREFIX: usize = 2;
    pub const TAG: usize = 16;
    pub(crate) const OVERHEAD: usize = Self::PREFIX + Self::TAG;
    pub const MAX_PLAINTEXT: usize = 16 * 1024;
    pub const MAX_RECORD: usize = Self::MAX_PLAINTEXT + Self::OVERHEAD;
    pub const CLIENT_HELLO: usize = KEY_BYTES;
    // NX responder: ephemeral key, tagged static key, and tag for the empty payload.
    pub const SERVER_HELLO: usize = 2 * KEY_BYTES + 2 * Self::TAG;

    pub fn record_size(prefix: [u8; Self::PREFIX]) -> Result<usize, Error> {
        let ciphertext = usize::from(u16::from_be_bytes(prefix));
        if !(Self::TAG + 1..=Self::MAX_PLAINTEXT + Self::TAG).contains(&ciphertext) {
            return Err(Error::RecordSize);
        }
        Ok(Self::PREFIX + ciphertext)
    }
}

#[derive(PartialEq, Eq)]
enum HandshakePhase {
    ClientHello,
    ClientAwaitingServer,
    ServerAwaitingClient,
}

enum State {
    Handshaking(HandshakePhase, Box<HandshakeState>),
    AwaitingTrust(TransportState, [u8; KEY_BYTES]),
    Established(TransportState),
    Failed,
}

/// One full-duplex secure mining connection. Own a new instance per TCP connection.
pub struct MiningNoise {
    state: State,
}

impl MiningNoise {
    fn handshake(lane: Lane, key: Option<&[u8; KEY_BYTES]>) -> Result<Box<HandshakeState>, Error> {
        let mut prologue = PROLOGUE.to_vec();
        prologue.push(lane as u8);
        let params = PATTERN.parse().map_err(|_| Error::Crypto)?;
        let builder =
            Builder::with_resolver(params, Box::new(dh::MiningResolver)).prologue(&prologue)?;
        let handshake = match key {
            Some(key) => builder.local_private_key(key)?.build_responder()?,
            None => builder.build_initiator()?,
        };
        Ok(Box::new(handshake))
    }

    pub fn client(lane: Lane) -> Result<Self, Error> {
        Ok(Self {
            state: State::Handshaking(HandshakePhase::ClientHello, Self::handshake(lane, None)?),
        })
    }

    pub fn server(lane: Lane, identity: &ServerIdentity) -> Result<Self, Error> {
        Ok(Self {
            state: State::Handshaking(
                HandshakePhase::ServerAwaitingClient,
                Self::handshake(lane, Some(identity.private_key()))?,
            ),
        })
    }

    fn take_handshake(&mut self, expected: HandshakePhase) -> Result<Box<HandshakeState>, Error> {
        match std::mem::replace(&mut self.state, State::Failed) {
            State::Handshaking(phase, handshake) if phase == expected => Ok(handshake),
            state => {
                self.state = state;
                Err(Error::State)
            }
        }
    }

    pub fn client_hello(&mut self) -> Result<[u8; EncryptedPacketSizes::CLIENT_HELLO], Error> {
        let mut handshake = self.take_handshake(HandshakePhase::ClientHello)?;
        let mut hello = [0; EncryptedPacketSizes::CLIENT_HELLO];
        if handshake.write_message(&[], &mut hello)? != hello.len() {
            return Err(Error::Crypto);
        }
        self.state = State::Handshaking(HandshakePhase::ClientAwaitingServer, handshake);
        Ok(hello)
    }

    pub fn server_hello(
        &mut self,
        hello: &[u8],
    ) -> Result<[u8; EncryptedPacketSizes::SERVER_HELLO], Error> {
        let mut handshake = self.take_handshake(HandshakePhase::ServerAwaitingClient)?;
        if hello.len() != EncryptedPacketSizes::CLIENT_HELLO
            || handshake.read_message(hello, &mut [])? != 0
        {
            return Err(Error::RecordSize);
        }
        let mut reply = [0; EncryptedPacketSizes::SERVER_HELLO];
        if handshake.write_message(&[], &mut reply)? != reply.len() {
            return Err(Error::Crypto);
        }
        self.state = State::Established(handshake.into_transport_mode()?);
        Ok(reply)
    }

    pub fn client_finish(&mut self, hello: &[u8]) -> Result<[u8; KEY_BYTES], Error> {
        let mut handshake = self.take_handshake(HandshakePhase::ClientAwaitingServer)?;
        if hello.len() != EncryptedPacketSizes::SERVER_HELLO
            || handshake.read_message(hello, &mut [])? != 0
        {
            return Err(Error::RecordSize);
        }
        let identity = handshake
            .get_remote_static()
            .ok_or(Error::Crypto)?
            .try_into()
            .map_err(|_| Error::Crypto)?;
        self.state = State::AwaitingTrust(handshake.into_transport_mode()?, identity);
        Ok(identity)
    }

    /// Establish the session with an independently verified key. If using a
    /// pin file, use [`Self::pin_server`] instead.
    pub fn trust_server(&mut self, expected: &[u8; KEY_BYTES]) -> Result<(), Error> {
        self.establish_client(|identity| {
            if bool::from(identity.ct_eq(expected)) {
                Ok(())
            } else {
                Err(Error::IdentityMismatch)
            }
        })
    }

    /// Verify or persist an endpoint pin and establish the session in one
    /// operation. Windows always requires an independently verified key.
    /// Returns true if a new pin was saved.
    pub fn pin_server(
        &mut self,
        path: &Path,
        required: Option<&[u8; KEY_BYTES]>,
    ) -> Result<bool, Error> {
        self.establish_client(|identity| verify_or_pin_server(path, identity, required))
    }

    fn establish_client<T>(
        &mut self,
        verify: impl FnOnce(&[u8; KEY_BYTES]) -> Result<T, Error>,
    ) -> Result<T, Error> {
        match std::mem::replace(&mut self.state, State::Failed) {
            State::AwaitingTrust(transport, identity) => {
                let verified = verify(&identity)?;
                self.state = State::Established(transport);
                Ok(verified)
            }
            state => {
                self.state = state;
                Err(Error::State)
            }
        }
    }

    pub fn seal(&mut self, plaintext: &[u8], record: &mut [u8]) -> Result<usize, Error> {
        use EncryptedPacketSizes as Sizes;
        if !(1..=Sizes::MAX_PLAINTEXT).contains(&plaintext.len()) {
            return Err(Error::RecordSize);
        }
        let ciphertext = plaintext.len() + Sizes::TAG;
        let size = Sizes::PREFIX + ciphertext;
        if record.len() < size {
            return Err(Error::RecordSize);
        }
        let State::Established(transport) = &mut self.state else {
            return Err(Error::State);
        };
        match transport.write_message(plaintext, &mut record[Sizes::PREFIX..size]) {
            Ok(n) if n == ciphertext => {
                record[..Sizes::PREFIX].copy_from_slice(&(ciphertext as u16).to_be_bytes());
                Ok(size)
            }
            _ => {
                self.state = State::Failed;
                Err(Error::Crypto)
            }
        }
    }

    pub fn open(&mut self, record: &[u8], plaintext: &mut [u8]) -> Result<usize, Error> {
        use EncryptedPacketSizes as Sizes;
        let State::Established(transport) = &mut self.state else {
            return Err(Error::State);
        };
        let prefix = record
            .get(..Sizes::PREFIX)
            .and_then(|bytes| bytes.try_into().ok());
        let size = prefix.and_then(|prefix| Sizes::record_size(prefix).ok());
        if size != Some(record.len()) {
            self.state = State::Failed;
            return Err(Error::RecordSize);
        }
        let payload = record.len() - Sizes::OVERHEAD;
        if plaintext.len() < payload {
            return Err(Error::RecordSize);
        }
        match transport.read_message(&record[Sizes::PREFIX..], &mut plaintext[..payload]) {
            Ok(n) if n == payload => Ok(n),
            _ => {
                plaintext[..payload].fill(0);
                self.state = State::Failed;
                Err(Error::Crypto)
            }
        }
    }
}
