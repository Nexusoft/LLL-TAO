use nexus_mining_noise::{
    verify_or_pin_server, EncryptedPacketSizes as Sizes, Error, Lane, MiningNoise, ServerIdentity,
    KEY_BYTES,
};
use std::fs;

fn handshake(lane: Lane, identity: &ServerIdentity) -> (MiningNoise, MiningNoise, [u8; KEY_BYTES]) {
    let mut client = MiningNoise::client(lane).unwrap();
    let mut server = MiningNoise::server(lane, identity).unwrap();
    let hello = client.client_hello().unwrap();
    let reply = server.server_hello(&hello).unwrap();
    let peer = client.client_finish(&reply).unwrap();
    (client, server, peer)
}

#[test]
fn nx_responder_requires_the_empty_payload_tag() {
    let dir = tempfile::tempdir().unwrap();
    let identity = ServerIdentity::load_or_create(&dir.path().join("node.key")).unwrap();

    let exchange = || {
        let mut client = MiningNoise::client(Lane::Legacy).unwrap();
        let mut server = MiningNoise::server(Lane::Legacy, &identity).unwrap();
        let reply = server
            .server_hello(&client.client_hello().unwrap())
            .unwrap();
        assert_eq!(reply.len(), 96);
        (client, reply)
    };

    let (mut client, reply) = exchange();
    assert_eq!(client.client_finish(&reply), Ok(*identity.public_key()));

    let (mut client, reply) = exchange();
    assert_eq!(client.client_finish(&reply[..80]), Err(Error::RecordSize));

    let (mut client, mut reply) = exchange();
    reply[95] ^= 1;
    assert_eq!(client.client_finish(&reply), Err(Error::Crypto));
}

#[test]
fn persistent_identity_does_not_make_session_keys_shared() {
    let state = tempfile::tempdir().unwrap();
    let identity = state.path().join("mining.key");
    let pin = state.path().join("node.pin");
    let first_key = ServerIdentity::load_or_create(&identity).unwrap();
    let after_restart = ServerIdentity::load_or_create(&identity).unwrap();
    assert_eq!(first_key.public_key(), after_restart.public_key());

    let (mut client, mut server, peer) = handshake(Lane::Legacy, &first_key);
    let (mut second, mut second_server, second_peer) = handshake(Lane::Legacy, &after_restart);
    assert_eq!(&peer, first_key.public_key());
    assert_eq!(peer, second_peer);
    let mut record = [0; Sizes::MAX_RECORD];
    let same_genesis = [0xa1; 32];
    assert_eq!(client.seal(&same_genesis, &mut record), Err(Error::State));
    let required = cfg!(windows).then_some(first_key.public_key());
    assert!(client.pin_server(&pin, required).unwrap());
    assert!(!second.pin_server(&pin, required).unwrap());

    let mut other_record = [0; Sizes::MAX_RECORD];
    let n = client.seal(&same_genesis, &mut record).unwrap();
    assert_eq!(n, same_genesis.len() + Sizes::TAG + Sizes::PREFIX);
    assert_eq!(second.seal(&same_genesis, &mut other_record).unwrap(), n);
    assert_ne!(&record[..n], &other_record[..n]);

    let mut plain = [0; Sizes::MAX_PLAINTEXT];
    assert_eq!(
        server.open(&record[..n], &mut plain).unwrap(),
        same_genesis.len()
    );
    assert_eq!(&plain[..same_genesis.len()], &same_genesis);
    assert_eq!(
        second_server.open(&record[..n], &mut plain),
        Err(Error::Crypto)
    );

    let payload = vec![0x28; Sizes::MAX_PLAINTEXT];
    let size = server.seal(&payload, &mut record).unwrap();
    assert_eq!(size, Sizes::MAX_RECORD);
    assert_eq!(
        client.open(&record[..size], &mut plain).unwrap(),
        payload.len()
    );
    assert_eq!(plain.as_slice(), payload);
}

#[test]
fn established_session_survives_identity_replacement_and_setup_errors() {
    let dir = tempfile::tempdir().unwrap();
    let identity_file = dir.path().join("node.key");
    let pin_file = dir.path().join("node.pin");
    let identity = ServerIdentity::load_or_create(&identity_file).unwrap();
    let (mut client, mut server, _) = handshake(Lane::Stateless, &identity);
    assert_eq!(
        client.pin_server(&pin_file, Some(identity.public_key())),
        Ok(true)
    );
    let mut record = [0; 32];
    let mut plain = [0; 4];
    let n = client.seal(b"work", &mut record).unwrap();
    assert_eq!(server.open(&record[..n], &mut plain), Ok(4));

    fs::remove_file(&identity_file).unwrap();
    let replacement = ServerIdentity::load_or_create(&identity_file).unwrap();
    drop(identity);
    let (mut newcomer, _, _) = handshake(Lane::Stateless, &replacement);
    let expected = Some(replacement.public_key());
    assert_eq!(
        newcomer.pin_server(&pin_file, expected),
        Err(Error::IdentityMismatch)
    );
    assert_eq!(newcomer.seal(b"work", &mut record), Err(Error::State));

    fs::remove_file(&pin_file).unwrap();
    assert_eq!(client.pin_server(&pin_file, expected), Err(Error::State));
    assert!(!pin_file.exists());
    assert_eq!(
        client.trust_server(replacement.public_key()),
        Err(Error::State)
    );
    assert_eq!(client.client_hello(), Err(Error::State));
    assert_eq!(client.client_finish(&[]), Err(Error::State));
    assert_eq!(server.server_hello(&[]), Err(Error::State));

    let n = client.seal(b"more", &mut record).unwrap();
    assert_eq!(server.open(&record[..n], &mut plain), Ok(4));
    assert_eq!(&plain, b"more");
    let n = server.seal(b"done", &mut record).unwrap();
    assert_eq!(client.open(&record[..n], &mut plain), Ok(4));
    assert_eq!(&plain, b"done");
}

#[test]
fn zeroizing_cipher_interoperates_with_the_default_snow_provider() {
    let dir = tempfile::tempdir().unwrap();
    let identity = ServerIdentity::load_or_create(&dir.path().join("node.key")).unwrap();
    let mut server = MiningNoise::server(Lane::Legacy, &identity).unwrap();
    let mut client = snow::Builder::new("Noise_NX_25519_ChaChaPoly_SHA256".parse().unwrap())
        .prologue(b"Nexus Mining Noise v1\x01")
        .unwrap()
        .build_initiator()
        .unwrap();
    let mut hello = [0; Sizes::CLIENT_HELLO];
    assert_eq!(client.write_message(&[], &mut hello), Ok(hello.len()));
    let reply = server.server_hello(&hello).unwrap();
    assert_eq!(client.read_message(&reply, &mut []), Ok(0));
    assert_eq!(
        client.get_remote_static(),
        Some(identity.public_key().as_slice())
    );
    let mut client = client.into_transport_mode().unwrap();

    let mut record = [0; 32];
    let mut plain = [0; 4];
    for payload in [b"work", b"more"] {
        let n = client
            .write_message(payload, &mut record[Sizes::PREFIX..])
            .unwrap();
        record[..Sizes::PREFIX].copy_from_slice(&(n as u16).to_be_bytes());
        assert_eq!(server.open(&record[..n + Sizes::PREFIX], &mut plain), Ok(4));
        assert_eq!(&plain, payload);

        let n = server.seal(payload, &mut record).unwrap();
        assert_eq!(
            client.read_message(&record[Sizes::PREFIX..n], &mut plain),
            Ok(4)
        );
        assert_eq!(&plain, payload);
    }
}

#[test]
fn pin_mismatch_and_unreadable_identity_are_not_overwritten() {
    let state = tempfile::tempdir().unwrap();
    let identity = state.path().join("mining.key");
    let pin = state.path().join("node.pin");
    let key = ServerIdentity::load_or_create(&identity).unwrap();
    let replacement = ServerIdentity::load_or_create(&state.path().join("other.key")).unwrap();
    let (_, _, peer) = handshake(Lane::Stateless, &key);
    let (mut client, _, other) = handshake(Lane::Stateless, &replacement);
    assert_eq!(
        verify_or_pin_server(&pin, &other, Some(&peer)),
        Err(Error::IdentityMismatch)
    );
    assert!(!pin.exists());
    assert!(verify_or_pin_server(&pin, &peer, Some(&peer)).unwrap());
    assert_eq!(
        verify_or_pin_server(&pin, &other, Some(&other)),
        Err(Error::IdentityMismatch)
    );
    assert_eq!(fs::read(&pin).unwrap(), peer);
    assert_eq!(client.trust_server(&peer), Err(Error::IdentityMismatch));
    assert_eq!(client.trust_server(&other), Err(Error::State));

    fs::write(&identity, b"broken").unwrap();
    assert!(matches!(
        ServerIdentity::load_or_create(&identity),
        Err(Error::Storage)
    ));
    assert_eq!(fs::read(&identity).unwrap(), b"broken");
}

#[test]
fn tampering_replays_and_cross_lane_handshakes_are_rejected() {
    let dir = tempfile::tempdir().unwrap();
    let key = ServerIdentity::load_or_create(&dir.path().join("node.key")).unwrap();
    let mut client = MiningNoise::client(Lane::Legacy).unwrap();
    let mut server = MiningNoise::server(Lane::Stateless, &key).unwrap();
    let reply = server
        .server_hello(&client.client_hello().unwrap())
        .unwrap();
    assert_eq!(client.client_finish(&reply), Err(Error::Crypto));

    for tamper in [false, true] {
        let (mut client, mut server, peer) = handshake(Lane::Stateless, &key);
        client.trust_server(&peer).unwrap();
        let mut record = [0; 20];
        let n = client.seal(b"LL", &mut record).unwrap();
        let mut out = [0; 2];
        if tamper {
            record[n - 1] ^= 1;
        } else {
            assert_eq!(server.open(&record[..n], &mut out), Ok(2));
            assert_eq!(&out, b"LL");
        }
        assert_eq!(server.open(&record[..n], &mut out), Err(Error::Crypto));
        assert_eq!(server.open(&record[..n], &mut out), Err(Error::State));
    }

    let (mut client, mut server, peer) = handshake(Lane::Legacy, &key);
    client.trust_server(&peer).unwrap();
    let mut record = [0; 20];
    let n = client.seal(b"LL", &mut record).unwrap();
    assert_eq!(
        server.open(&record[..n - 1], &mut [0; 2]),
        Err(Error::RecordSize)
    );
    assert_eq!(server.open(&record[..n], &mut [0; 2]), Err(Error::State));
    assert_eq!(Sizes::record_size([0, 16]), Err(Error::RecordSize));
    assert_eq!(Sizes::record_size([255, 255]), Err(Error::RecordSize));
}
