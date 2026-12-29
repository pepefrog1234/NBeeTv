// Muse Gadget SDK (Meta Platforms, Apache-2.0), BLE setup v5.
// Port of NBeeTV's MusePairing.swift. Only local setup and outbound chat are
// supported. No shell, Wi-Fi configuration or remote control surface.
use crate::{ble, link, vault, Credentials, Error, Event, Events};
use aes_gcm::{
    aead::{Aead, KeyInit, Payload},
    Aes256Gcm,
};
use base64::{engine::general_purpose::URL_SAFE_NO_PAD as B64, Engine};
use hkdf::Hkdf;
use p256::{ecdh::diffie_hellman, elliptic_curve::sec1::ToEncodedPoint, PublicKey, SecretKey};
use rand_core::{OsRng, RngCore};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use tokio::{
    sync::{mpsc, oneshot},
    time::{self, Duration},
};
use uuid::Uuid;
use zeroize::Zeroizing;

const LABEL: &str = "hatch-link ble setup v1";
const MAX: usize = 8192;
type Result<T> = std::result::Result<T, Error>;

#[derive(Default)]
struct Packets {
    part: u8,
    total: u8,
    data: Vec<u8>,
}

impl Packets {
    fn receive(&mut self, packet: &[u8]) -> Result<Option<Vec<u8>>> {
        if packet.is_empty() || packet.len() > MAX {
            return Err(Error::Pairing);
        }
        if packet[0] != 0xfe {
            *self = Self::default();
            return Ok(Some(packet.to_vec()));
        }
        let [_, i, n, rest @ ..] = packet else {
            return Err(Error::Pairing);
        };
        if *i == 0 {
            *self = Self {
                total: *n,
                ..Self::default()
            }
        }
        if *n != self.total || *i != self.part || *i >= *n || self.data.len() + rest.len() > MAX {
            return Err(Error::Pairing);
        }
        self.data.extend_from_slice(rest);
        self.part += 1;
        Ok((self.part == self.total).then(|| std::mem::take(self).data))
    }

    fn split(data: &[u8], limit: usize) -> Result<Vec<Vec<u8>>> {
        let size = limit.min(160).saturating_sub(3);
        if size == 0 || data.is_empty() || data.len() > MAX {
            return Err(Error::Pairing);
        }
        let n = u8::try_from(data.len().div_ceil(size)).map_err(|_| Error::Pairing)?;
        Ok(data
            .chunks(size)
            .enumerate()
            .map(|(i, part)| {
                let mut packet = vec![0xfe, i as u8, n];
                packet.extend_from_slice(part);
                packet
            })
            .collect())
    }
}

struct Identity {
    mac: String,
    suffix: String,
    version: &'static str,
}
impl Identity {
    fn new(mut bytes: [u8; 6], version: &'static str) -> Self {
        // Random locally administered address, never the computer's hardware MAC.
        bytes[0] = (bytes[0] & 0xfc) | 2;
        let mac = bytes
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect::<Vec<_>>()
            .join(":");
        let suffix = mac[9..].replace(':', "");
        Self {
            mac,
            suffix,
            version,
        }
    }
    fn node(&self) -> String {
        format!("gadget-{}", self.suffix)
    }
    fn info(&self) -> Value {
        json!({"node_id":self.node(),"mac":self.mac,"device_id":format!("hatch-link:{}",self.mac),
          "model":"hatch_link","pairing_auth":"none","pairing_auth_epoch":0,"pairing_policy":"confirm_press"})
    }
}

fn decode(v: &Value) -> Result<Vec<u8>> {
    let s = v
        .as_str()
        .filter(|s| !s.is_empty() && s.len() <= MAX)
        .ok_or(Error::Pairing)?;
    B64.decode(s).map_err(|_| Error::Pairing)
}
fn valid_token(s: &str) -> bool {
    s.len() == 48
        && s.strip_prefix("mgst_")
            .is_some_and(|v| B64.decode(v).is_ok_and(|b| b.len() == 32))
}
struct Session {
    rx: Aes256Gcm,
    tx: Aes256Gcm,
    id: String,
    received: u64,
    sent: u64,
}
impl Session {
    fn start(
        identity: &Identity,
        hello: &Value,
        key: SecretKey,
        nonce: [u8; 16],
    ) -> Result<(Self, Value)> {
        if hello["version"] != 5
            || hello["pairing_auth"] != "none"
            || hello["pairing_policy"] != "confirm_press"
        {
            return Err(Error::Pairing);
        }
        let mobile = decode(&hello["mobile_pub"])?;
        let mobile_nonce = decode(&hello["mobile_nonce"])?;
        if mobile.len() != 65 || mobile[0] != 4 || mobile_nonce.len() != 16 {
            return Err(Error::Pairing);
        }
        let peer = PublicKey::from_sec1_bytes(&mobile).map_err(|_| Error::Pairing)?;
        let shared = diffie_hellman(key.to_nonzero_scalar(), peer.as_affine());
        let public = B64.encode(key.public_key().to_encoded_point(false));
        let encoded_nonce = B64.encode(nonce);
        let mac = &identity.mac;
        let transcript = format!(
            "hatch-link-pairing-v5
version=5
initiator_role=mobile
responder_role=link
device_id=hatch-link:{mac}
node_id={}
mac={mac}
model=hatch_link
firmware_version={}
selected_cipher_suite=p256-hkdf-sha256-aes-gcm-v1
pairing_auth=none
pairing_auth_epoch=0
pairing_policy=confirm_press
confirm_timeout_seconds=60
mobile_pub={}
device_pub={public}
mobile_nonce={}
device_nonce={encoded_nonce}",
            identity.node(),
            identity.version,
            B64.encode(mobile),
            B64.encode(&mobile_nonce)
        );
        let hash = Sha256::digest(transcript);
        let salt = Sha256::new()
            .chain_update(&mobile_nonce)
            .chain_update(nonce)
            .chain_update(hash)
            .finalize();
        let mut secret = Zeroizing::new([0; 32]);
        Hkdf::<Sha256>::new(Some(&salt), shared.raw_secret_bytes())
            .expand(LABEL.as_bytes(), secret.as_mut())
            .map_err(|_| Error::Pairing)?;
        let hk = Hkdf::<Sha256>::from_prk(secret.as_ref()).map_err(|_| Error::Pairing)?;
        let cipher = |direction: &[u8]| -> Result<Aes256Gcm> {
            let mut key = Zeroizing::new([0; 32]);
            hk.expand(direction, key.as_mut())
                .map_err(|_| Error::Pairing)?;
            Ok(Aes256Gcm::new((&*key).into()))
        };
        let id = B64.encode(
            &Sha256::new()
                .chain_update("hatch-link session id v1")
                .chain_update(hash)
                .chain_update(shared.raw_secret_bytes())
                .finalize()[..16],
        );
        let mut ready = identity.info();
        ready["type"] = json!("pairing_ready");
        ready["version"] = json!(5);
        ready["firmware_version"] = json!(identity.version);
        ready["device_pub"] = json!(public);
        ready["device_nonce"] = json!(encoded_nonce);
        ready["transcript_hash"] = json!(B64.encode(hash));
        ready["session_id"] = json!(id);
        Ok((
            Self {
                rx: cipher(b"mobile->device")?,
                tx: cipher(b"device->mobile")?,
                id,
                received: 0,
                sent: 0,
            },
            ready,
        ))
    }
    fn record(&self, count: u64, sending: bool) -> Result<([u8; 12], String)> {
        if count == u64::MAX {
            return Err(Error::Pairing);
        }
        let mut iv = [0; 12];
        iv[0] = sending as u8;
        iv[4..].copy_from_slice(&count.to_be_bytes());
        let dir = if sending { "d2m" } else { "m2d" };
        Ok((iv, format!("{LABEL}|{}|{dir}|{count}", self.id)))
    }
    fn open(&mut self, msg: &Value) -> Result<Value> {
        if msg["session_id"] != self.id
            || msg["counter"].as_str() != Some(self.received.to_string().as_str())
        {
            return Err(Error::Pairing);
        }
        let (iv, aad) = self.record(self.received, false)?;
        let mut bytes = decode(&msg["ciphertext"])?;
        let tag = decode(&msg["tag"])?;
        if tag.len() != 16 {
            return Err(Error::Pairing);
        }
        bytes.extend(tag);
        let clear = Zeroizing::new(
            self.rx
                .decrypt(
                    (&iv).into(),
                    Payload {
                        msg: &bytes,
                        aad: aad.as_bytes(),
                    },
                )
                .map_err(|_| Error::Pairing)?,
        );
        let value = serde_json::from_slice(&clear).map_err(|_| Error::Pairing)?;
        self.received += 1;
        Ok(value)
    }
    fn seal(&mut self, msg: Value) -> Result<Value> {
        let (iv, aad) = self.record(self.sent, true)?;
        let bytes = self
            .tx
            .encrypt(
                (&iv).into(),
                Payload {
                    msg: msg.to_string().as_bytes(),
                    aad: aad.as_bytes(),
                },
            )
            .map_err(|_| Error::Pairing)?;
        let (cipher, tag) = bytes.split_at(bytes.len() - 16);
        let value = json!({"type":"pairing_encrypted","session_id":self.id,"counter":self.sent.to_string(),
            "ciphertext":B64.encode(cipher),"tag":B64.encode(tag)});
        self.sent += 1;
        Ok(value)
    }
    fn status(&mut self, status: &str) -> Result<Value> {
        self.seal(json!({"type":"status","status":status}))
    }
}

fn credentials(msg: &Value, identity: &Identity, token: &str) -> Result<Credentials> {
    let printable = |v: &str| !v.is_empty() && v.bytes().all(|b| (33..=126).contains(&b));
    let field = |name: &str| {
        msg[name]
            .as_str()
            .filter(|v| printable(v))
            .map(str::to_owned)
            .ok_or(Error::Credentials)
    };
    if msg["token_type"] != "device" || !msg["ssid"].is_string() || !msg["password"].is_string() {
        return Err(Error::Credentials);
    }
    let host = |name: &str, choices: &[&str]| -> Result<String> {
        let s = match msg.get(name) {
            None => "",
            Some(v) => v.as_str().ok_or(Error::Server)?,
        };
        if s.is_empty() {
            Ok(choices[0].to_owned())
        } else if choices.contains(&s) {
            Ok(s.to_owned())
        } else {
            Err(Error::Server)
        }
    };
    let roots = ["https://api.muse.ai", "https://hatch-api.meta.ai"];
    host("api_url", &roots)?;
    Ok(Credentials {
        access_token: field("access_token")?,
        refresh_token: field("refresh_token")?,
        device_id: identity.node(),
        api_url: host("api_url_v2", &roots)?,
        noise_host: host("noise_host", &["hatch.metaaivm.com"])?,
        preferred_vm_id: msg["preferred_vm_id"]
            .as_str()
            .filter(|v| printable(v) && v.len() <= 64)
            .map(str::to_owned),
        sdk_token: token.to_owned(),
        session_id: Uuid::new_v4().to_string(),
        refresh_hold_until: 0,
    })
}

// Checks the routing table without sending a datagram or resolving a name.
fn online() -> bool {
    [
        ("0.0.0.0:0", "192.0.2.1:443"),
        ("[::]:0", "[2001:db8::1]:443"),
    ]
    .iter()
    .any(|(local, peer)| {
        std::net::UdpSocket::bind(local)
            .and_then(|s| s.connect(peer))
            .is_ok()
    })
}

struct Phone<'a> {
    writes: mpsc::Receiver<(Vec<u8>, usize)>,
    notifications: mpsc::Sender<Vec<u8>>,
    events: &'a Events,
    identity: Identity,
    limit: usize,
}
impl Phone<'_> {
    async fn notify(&self, reply: Value) -> Result<()> {
        for packet in Packets::split(reply.to_string().as_bytes(), self.limit)? {
            self.notifications
                .send(packet)
                .await
                .map_err(|_| Error::Bluetooth)?;
            time::sleep(Duration::from_millis(50)).await;
        }
        Ok(())
    }
    async fn request(&mut self) -> Result<Value> {
        let mut packets = Packets::default();
        loop {
            let (part, limit) = self.writes.recv().await.ok_or(Error::Bluetooth)?;
            if self.limit == 0 {
                self.events.send(Event::Connected, "");
            }
            self.limit = limit;
            if let Some(bytes) = packets.receive(&part)? {
                let msg: Value = serde_json::from_slice(&bytes).map_err(|_| Error::Pairing)?;
                if msg["action"] != "get_device_info" {
                    return Ok(msg);
                }
                let mut info = self.identity.info();
                info["type"] = json!("device_info");
                info["version"] = json!(self.identity.version);
                info["build_sha"] = json!("");
                info["pairing_protocol"] = json!(5);
                info["network_ready"] = json!(online());
                self.notify(info).await?;
                self.events.send(Event::DeviceInfo, "");
            }
        }
    }
    async fn encrypted(&mut self, session: &mut Session) -> Result<Value> {
        let command = self.request().await?;
        if command["action"] != "pairing_encrypted" {
            return Err(Error::Pairing);
        }
        session.open(&command)
    }
    async fn provision(
        &mut self,
        session: &mut Session,
        token: &str,
        created: &mut Option<String>,
    ) -> Result<()> {
        loop {
            let msg = self.encrypted(session).await?;
            match msg["action"].as_str() {
                Some("wifi_scan") => {
                    let mut networks = vec![];
                    if online() {
                        networks.push(
                            json!({"ssid":"Use current connection","rssi":-40,"secure":false}),
                        );
                    }
                    self.notify(
                        session.seal(json!({"type":"wifi_scan_result","networks":networks}))?,
                    )
                    .await?;
                }
                Some("provision_v2") => {
                    if !online() {
                        self.notify(session.status("wifi_failed")?).await?;
                        continue;
                    }
                    let mut c = credentials(&msg, &self.identity, token)?;
                    drop(msg);
                    self.notify(session.status("wifi_connecting")?).await?;
                    self.notify(session.status("wifi_connected")?).await?;
                    self.events.send(Event::Verifying, "");
                    link::verify(&mut c).await?;
                    *created = Some(c.session_id.clone());
                    return vault::add(&c).await;
                }
                _ => self.notify(session.status("error_unknown_action")?).await?,
            }
        }
    }

    async fn setup(
        &mut self,
        token: &str,
        approval: oneshot::Receiver<()>,
        created: &mut Option<String>,
    ) -> Result<Session> {
        let hello = self.request().await?;
        if hello["action"] != "pairing_client_hello" {
            return Err(Error::Pairing);
        }
        let mut nonce = [0; 16];
        OsRng.fill_bytes(&mut nonce);
        let (mut session, ready) =
            Session::start(&self.identity, &hello, SecretKey::random(&mut OsRng), nonce)?;
        self.events.send(Event::Handshake, "");
        self.notify(ready).await?;
        let finished = time::timeout(Duration::from_secs(60), self.encrypted(&mut session))
            .await
            .map_err(|_| Error::Timeout)??;
        if finished != json!({"action":"pairing_client_finished"}) {
            return Err(Error::Pairing);
        }
        self.notify(session.status("confirm_required")?).await?;
        self.events.send(Event::Approval, "");
        time::timeout(Duration::from_secs(60), approval)
            .await
            .map_err(|_| Error::Timeout)?
            .map_err(|_| Error::Cancelled)?;
        // Never send the SDK token until the user confirms this exact session.
        self.notify(
            session
                .seal(json!({"type":"status","status":"pairing_confirmed","sdk_token":token}))?,
        )
        .await?;
        self.events.send(Event::Allowed, "");
        let result = time::timeout(
            Duration::from_secs(120),
            self.provision(&mut session, token, created),
        )
        .await
        .map_err(|_| Error::Timeout)?;
        let Err(error) = result else {
            return Ok(session);
        };
        let status = match error {
            Error::Storage => "error_storage",
            Error::Server => "error_invalid_host",
            Error::Credentials => "error_missing_credentials",
            _ => "auth_failed",
        };
        let _ = self.notify(session.status(status)?).await;
        Err(error)
    }
}

pub async fn pair(
    token: &str,
    approve: oneshot::Receiver<()>,
    events: &Events,
    created: &mut Option<String>,
) -> Result<String> {
    if !valid_token(token) {
        return Err(Error::Token);
    }
    let mut bytes = [0; 6];
    OsRng.fill_bytes(&mut bytes);
    let identity = Identity::new(bytes, option_env!("NBTV_APP_VERSION").unwrap_or("1.0.0"));
    let name = format!("MuseGadget{}", identity.suffix.to_ascii_uppercase());
    let (input, writes) = mpsc::channel(256);
    let (notifications, output) = mpsc::channel(1);
    let mut phone = Phone {
        identity,
        events,
        writes,
        notifications,
        limit: 0,
    };
    events.send(Event::Advertising, &name);
    let radio = ble::run(name, input, output);
    tokio::pin!(radio);
    let mut session = tokio::select! {
        _ = &mut radio => return Err(Error::Bluetooth),
        _ = time::sleep(Duration::from_secs(600)) => return Err(Error::Timeout),
        r = phone.setup(token,approve,created) => r?,
    };
    // Verification and storage have succeeded. A phone may unsubscribe as
    // soon as it sees auth_ok, before the last pacing delay has elapsed.
    let ack = session.status("auth_ok")?;
    tokio::select! {
        _ = &mut radio => (),
        _ = time::sleep(Duration::from_secs(6)) => (),
        _ = async {
            let _ = phone.notify(ack).await;
            time::sleep(Duration::from_millis(1500)).await;
        } => (),
    }
    Ok(phone.identity.node())
}

#[cfg(test)]
mod tests {
    use super::*;
    // Official Muse Gadget SDK linux/tests/vectors/link_pairing_v5.json, public
    // community_gadget_v5 fixture. Never accesses a phone or an account.
    #[test]
    fn sdk_v5() {
        let identity = Identity::new([2, 0, 0, 0, 0, 1], "1.0.0");
        let hello = json!({"version":5,"pairing_auth":"none","pairing_policy":"confirm_press",
            "mobile_pub":"BGsX0fLhLEJH-Lzm5WOkQPJ3A32BLeszoPShOUXYmMKWT-NC4v4af5uO5-tKfA-eFivOM1drMV7Oy7ZAaDe_UfU",
            "mobile_nonce":"AAECAwQFBgcICQoLDA0ODw"});
        let mut key = [0; 32];
        key[31] = 2;
        let (mut session, ready) = Session::start(
            &identity,
            &hello,
            SecretKey::from_slice(&key).unwrap(),
            std::array::from_fn(|i| 16 + i as u8),
        )
        .unwrap();
        assert_eq!(
            ready["transcript_hash"],
            "2NckJ0IGsxPQ4g9th7FFUq1oIVXDozG6etaBUNs62CY"
        );
        assert_eq!(ready["session_id"], "4HPQsju8Cl8H-rU0oos3rw");
        let finished = json!({"session_id":ready["session_id"],"counter":"0","tag":"9Ifpr5gEbjdFkOvsRGpRfQ",
            "ciphertext":"bLVRZ2fU0Hc0Ba2sHkwIn3LFPqIkJxf1dQbSpmWDdYV2iq89"});
        assert_eq!(
            session.open(&finished).unwrap(),
            json!({"action":"pairing_client_finished"})
        );
        assert!(session.open(&finished).is_err());
    }
    #[test]
    fn bounded_packets() {
        for n in [20, 85, 160, 517] {
            let mut packets = Packets::default();
            let data = vec![42; 1269];
            let chunks = Packets::split(&data, n).unwrap();
            let mut out = None;
            for chunk in chunks {
                assert!(chunk.len() <= n.min(160));
                out = packets.receive(&chunk).unwrap();
            }
            assert_eq!(out, Some(data));
            assert!(packets.receive(&[0xfe, 1, 2, 0]).is_err());
        }
        assert!(Packets::split(&[1; 8192], 20).is_err());
    }
    #[test]
    fn trust_boundaries() {
        assert!(valid_token(&format!("mgst_{}", "A".repeat(43))));
        assert!(!valid_token(&format!("mgst_{}B", "A".repeat(42))));
        let identity = Identity::new([2, 0, 0, 0, 0, 1], "1.0.0");
        let mut v = json!({"ssid":"private","password":"private","token_type":"device","access_token":"one","refresh_token":"two"});
        assert!(
            !serde_json::to_string(&credentials(&v, &identity, "test").unwrap())
                .unwrap()
                .contains("private")
        );
        for field in ["api_url", "api_url_v2", "noise_host"] {
            v[field] = json!("https://api.muse.ai.example");
            assert!(matches!(
                credentials(&v, &identity, "test"),
                Err(Error::Server)
            ));
            v.as_object_mut().unwrap().remove(field);
        }
    }
}
