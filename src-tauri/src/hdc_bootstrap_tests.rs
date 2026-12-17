use super::*;
use crate::security::test_adb_binding_material;
use std::thread;

fn pair() -> (TcpStream, TcpStream) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let tablet = TcpStream::connect(listener.local_addr().unwrap()).unwrap();
    let (host, _) = listener.accept().unwrap();
    (host, tablet)
}

fn hello(token: [u8; 16], has_binding: u8) -> Vec<u8> {
    let mut body = token.to_vec();
    body.push(has_binding);
    encode_anhb(TABLET_HELLO, &body)
}

#[test]
fn pairing_code_matches_tablet_vector() {
    let material = test_adb_binding_material();
    assert_eq!(material.pairing_code(&[4; 16], &[5; 16]), "017647");
}

#[test]
fn harmony_binding_reference_vector() {
    let key = "FMR0223C13000649";
    let reference = BindingMaterial::harmony_binding_reference(key);
    assert_eq!(
        reference,
        "a31506dc80153256e12fa70292c4750108dc7f619075f9e7adcc13ad00dfa73e"
    );
    #[cfg(windows)]
    assert_ne!(reference, crate::receiver::binding_reference_for(key, "0"));
}

#[test]
fn host_bootstrap_ignores_wrong_token_then_accepts_right_one() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let tablet = thread::spawn(move || {
        let mut wrong = TcpStream::connect(address).unwrap();
        wrong.write_all(&hello([9; 16], 0)).unwrap();
        // The host must close the impostor.
        let mut byte = [0u8; 1];
        assert!(matches!(wrong.read(&mut byte), Ok(0) | Err(_)));
        let mut right = TcpStream::connect(address).unwrap();
        right.write_all(&hello([7; 16], 1)).unwrap();
        right
    });
    let (_stream, has_binding) = accept_with_token(
        &listener,
        [7; 16],
        Instant::now() + Duration::from_secs(10),
        &CancellationToken::new(),
    )
    .unwrap();
    assert!(has_binding);
    tablet.join().unwrap();
}

#[test]
fn host_bootstrap_times_out_without_right_token() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let result = accept_with_token(
        &listener,
        [7; 16],
        Instant::now() + Duration::from_millis(150),
        &CancellationToken::new(),
    );
    assert!(result.is_err());
}

#[test]
fn pairing_declined_on_pc_stores_nothing() {
    let (mut host, mut tablet) = pair();
    let tablet = thread::spawn(move || {
        let (kind, body) = read_anhb(&mut tablet).unwrap();
        assert_eq!((kind, body.len()), (PAIR_OFFER, 69 + 16));
        tablet
            .write_all(&encode_anhb(PAIR_NONCE, &[5; 16]))
            .unwrap();
        read_anhb(&mut tablet).unwrap()
    });
    let material = test_adb_binding_material();
    let mut shown = String::new();
    let result = host_pair(&mut host, &material, |code| {
        shown = code.to_string();
        false
    });
    assert!(result.is_err());
    assert_eq!(shown.len(), 6);
    assert_eq!(tablet.join().unwrap(), (PAIR_CANCEL, vec![1]));
}

#[test]
fn pairing_accepted_when_commitment_matches() {
    let (mut host, mut tablet) = pair();
    let material = test_adb_binding_material();
    let commitment = material.commitment();
    let tablet = thread::spawn(move || {
        read_anhb(&mut tablet).unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_NONCE, &[5; 16]))
            .unwrap();
        assert_eq!(read_anhb(&mut tablet).unwrap().0, PAIR_CONFIRMED);
        tablet
            .write_all(&encode_anhb(PAIR_SAVED, &commitment))
            .unwrap();
    });
    host_pair(&mut host, &material, |_| true).unwrap();
    tablet.join().unwrap();
}

#[test]
fn pairing_commitment_mismatch_rejected() {
    let (mut host, mut tablet) = pair();
    let tablet = thread::spawn(move || {
        read_anhb(&mut tablet).unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_NONCE, &[5; 16]))
            .unwrap();
        read_anhb(&mut tablet).unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_SAVED, &[0xAA; 32]))
            .unwrap();
    });
    let material = test_adb_binding_material();
    assert!(host_pair(&mut host, &material, |_| true).is_err());
    tablet.join().unwrap();
}

#[test]
fn proceed_frame_is_empty_kind_7() {
    let (mut host, mut tablet) = pair();
    host_proceed(&mut host).unwrap();
    assert_eq!(read_anhb(&mut tablet).unwrap(), (PROCEED, vec![]));
    assert_eq!(encode_anhb(PROCEED, &[]), b"ANHB\x01\x07\x00\x00");
}

#[test]
fn binding_profile_without_platform_defaults_to_android() {
    let profile: crate::state::BindingProfile =
        serde_json::from_str(r#"{"model":"Pixel 8","versionCode":50}"#).unwrap();
    assert_eq!(profile.platform, "android");
    assert_eq!(crate::state::BindingProfile::default().platform, "android");
}

#[test]
fn slow_drip_impostor_is_dropped_and_real_tablet_accepted() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let impostor = thread::spawn(move || {
        let mut slow = TcpStream::connect(address).unwrap();
        // Declares a 256-byte body of hello kind, then drips one byte at a time.
        let mut frame = b"ANHB\x01\x01\x01\x00".to_vec();
        frame.extend_from_slice(&[0u8; 256]);
        for byte in frame {
            if slow.write_all(&[byte]).is_err() {
                break;
            }
            thread::sleep(Duration::from_millis(900));
        }
    });
    let tablet = thread::spawn(move || {
        thread::sleep(Duration::from_millis(300));
        let mut right = TcpStream::connect(address).unwrap();
        right.write_all(&hello([7; 16], 0)).unwrap();
        right
    });
    let started = Instant::now();
    let (_stream, has_binding) = accept_with_token(
        &listener,
        [7; 16],
        Instant::now() + Duration::from_secs(30),
        &CancellationToken::new(),
    )
    .unwrap();
    assert!(!has_binding);
    // The impostor holds the loop for at most one hello window (3 s).
    assert!(started.elapsed() < Duration::from_secs(6));
    tablet.join().unwrap();
    drop(impostor);
}

#[test]
fn read_anhb_rejects_oversized_length_and_bad_magic() {
    let mut oversized: &[u8] = b"ANHB\x01\x01\x01\x01";
    assert!(read_anhb(&mut oversized).is_err());
    let mut bad: &[u8] = b"XXXX\x01\x01\x00\x00";
    assert!(read_anhb(&mut bad).is_err());
}

#[test]
fn concurrent_pairing_allows_tablet_confirm_or_cancel_first() {
    // Case 1: Tablet sends PAIR_SAVED before PC confirms.
    let (mut host, mut tablet) = pair();
    let material = test_adb_binding_material();
    let commitment = material.commitment();
    let tablet_handle = thread::spawn(move || {
        read_anhb(&mut tablet).unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_NONCE, &[5; 16]))
            .unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_SAVED, &commitment))
            .unwrap();
        assert_eq!(read_anhb(&mut tablet).unwrap().0, PAIR_CONFIRMED);
    });
    let (tx, rx) = std::sync::mpsc::channel();
    let pc_handle = thread::spawn(move || {
        thread::sleep(Duration::from_millis(60));
        tx.send(true).unwrap();
    });
    host_pair_concurrent(
        &mut host,
        &material,
        |code| assert_eq!(code.len(), 6),
        &rx,
        Instant::now() + Duration::from_secs(5),
    )
    .unwrap();
    pc_handle.join().unwrap();
    tablet_handle.join().unwrap();

    // Case 2: Tablet cancels before PC answers; PC unblocks immediately.
    let (mut host, mut tablet) = pair();
    let tablet_handle = thread::spawn(move || {
        read_anhb(&mut tablet).unwrap();
        tablet
            .write_all(&encode_anhb(PAIR_NONCE, &[5; 16]))
            .unwrap();
        thread::sleep(Duration::from_millis(30));
        tablet
            .write_all(&encode_anhb(PAIR_CANCEL, &[CANCEL_USER]))
            .unwrap();
    });
    let (_tx, rx) = std::sync::mpsc::channel::<bool>();
    let started = Instant::now();
    let err = host_pair_concurrent(
        &mut host,
        &material,
        |_| {},
        &rx,
        Instant::now() + Duration::from_secs(10),
    )
    .unwrap_err();
    assert_eq!(err, "平板已取消配对");
    assert!(started.elapsed() < Duration::from_secs(2));
    tablet_handle.join().unwrap();
}
