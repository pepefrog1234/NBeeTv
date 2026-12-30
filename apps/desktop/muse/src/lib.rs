// Backend shared by the Windows and Linux desktop apps.
#[derive(Clone, PartialEq, Eq, serde::Serialize, serde::Deserialize, zeroize::ZeroizeOnDrop)]
pub struct Credentials {
    pub access_token: String,
    pub refresh_token: String,
    pub device_id: String,
    pub api_url: String,
    pub noise_host: String,
    pub preferred_vm_id: Option<String>,
    pub sdk_token: String,
    pub session_id: String,
    pub refresh_hold_until: u64,
}

#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    Bluetooth = 1,
    Pairing,
    Timeout,
    Token,
    Credentials,
    Network,
    Server,
    Rejected,
    Uncertain,
    Storage,
    Cancelled,
    Sleeping,
}

mod ble;
mod link;
mod pairing;
mod vault;

use std::{
    ffi::{c_char, CStr},
    ptr,
    sync::mpsc as events,
    thread,
};
use tokio::sync::{mpsc, oneshot, watch};
use zeroize::Zeroizing;

#[repr(i32)]
#[derive(Clone, Copy)]
enum Event {
    Unpaired = 1,
    Paired,
    Accepted,
    Advertising,
    Connected,
    DeviceInfo,
    Handshake,
    Approval,
    Allowed,
    Verifying,
    Sent,
    Review,
}
type Report = (u64, i32, String, String);
struct Events {
    generation: u64,
    reports: events::Sender<Report>,
}
impl Events {
    fn send(&self, event: Event, device: &str) {
        let _ = self
            .reports
            .send((self.generation, event as i32, device.into(), String::new()));
    }
    fn paired(&self, event: Event, device: &str, session: &str) {
        // A new pairing always gets a new session UUID. Never expose that
        // UUID to the preferences file or rely on a short BLE device name.
        use sha2::{Digest, Sha256};
        let tag = format!("{:x}", Sha256::digest(session.as_bytes()));
        let _ = self
            .reports
            .send((self.generation, event as i32, device.into(), tag));
    }
    fn fail(&self, error: Error) {
        let _ = self.reports.send((
            self.generation,
            -(error as i32),
            String::new(),
            String::new(),
        ));
    }
}

enum Command {
    Inspect,
    Accept,
    Unpair,
    Pair(Zeroizing<String>, oneshot::Receiver<()>),
    Send(String, Option<Vec<u8>>),
    Invalid,
}

// No credentials in the GUI. Bind all subsequent operations to the pairing
// the user inspected, even if another process changes the credential store.
#[derive(Default)]
struct Account {
    inspected: bool,
    accepted: bool,
    id: Option<String>,
}
impl Account {
    async fn execute(
        &mut self,
        cmd: Command,
        events: &Events,
        created: &mut Option<String>,
    ) -> Result<(), Error> {
        match cmd {
            Command::Inspect => {
                if let Some(saved) = vault::load().await? {
                    self.accepted = saved.accepted();
                    self.id = Some(saved.credentials.session_id.clone());
                    events.paired(
                        if self.accepted {
                            Event::Paired
                        } else {
                            Event::Review
                        },
                        &saved.credentials.device_id,
                        &saved.credentials.session_id,
                    );
                } else {
                    *self = Self::default();
                    events.send(Event::Unpaired, "");
                }
                self.inspected = true;
            }
            Command::Accept if self.inspected => {
                if let Some(id) = &self.id {
                    let record = vault::load().await?.ok_or(Error::Storage)?;
                    if record.credentials.session_id != *id {
                        return Err(Error::Credentials);
                    }
                    vault::update(&record.credentials, &record.credentials).await?;
                }
                self.accepted = true;
                events.send(Event::Accepted, "");
            }
            Command::Pair(token, approve) if self.accepted && self.id.is_none() => {
                let node = pairing::pair(token.trim(), approve, events, created).await?;
                let id = created.take().ok_or(Error::Pairing)?;
                events.paired(Event::Paired, &node, &id);
                self.id = Some(id);
            }
            Command::Unpair if self.inspected => {
                if let Some(id) = &self.id {
                    vault::remove(id).await?;
                }
                self.id = None;
                self.accepted = false;
                events.send(Event::Unpaired, "");
            }
            Command::Send(text, png) if self.accepted && self.id.is_some() => {
                let mut saved = vault::load().await?.ok_or(Error::Credentials)?;
                if !saved.accepted() || Some(&saved.credentials.session_id) != self.id.as_ref() {
                    return Err(Error::Credentials);
                }
                link::deliver(&mut saved.credentials, &text, png.as_deref()).await?;
                events.send(Event::Sent, "");
            }
            Command::Invalid => return Err(Error::Rejected),
            _ => return Err(Error::Cancelled),
        }
        Ok(())
    }
}

async fn worker(
    mut requests: mpsc::UnboundedReceiver<(u64, Command)>,
    mut cancel: watch::Receiver<u64>,
    reports: events::Sender<Report>,
) {
    let mut account = Account::default();
    while let Some((generation, cmd)) = requests.recv().await {
        // Explicit removal must survive a subsequent quit. Only pairing
        // and network work can be abandoned when the window closes.
        let removal = matches!(cmd, Command::Unpair);
        if generation != *cancel.borrow_and_update() && !removal {
            continue;
        }
        let events = Events {
            generation,
            reports: reports.clone(),
        };
        let mut created = None;
        // Dropping the losing future tears down BLE, HTTP and WebSocket I/O.
        let result = tokio::select! {
            biased;
            _ = cancel.changed(), if !removal => Err(Error::Cancelled),
            r=account.execute(cmd,&events,&mut created)=>r,
        };
        if let Err(error) = result {
            if let Some(id) = created {
                let _ = vault::remove(&id).await;
            }
            events.fail(error);
        }
    }
}

// Only the GUI owns this handle. The worker sleeps on a channel between actions.
pub struct MuseBackend {
    requests: mpsc::UnboundedSender<(u64, Command)>,
    cancel: watch::Sender<u64>,
    approval: Option<oneshot::Sender<()>>,
    events: events::Receiver<Report>,
    generation: u64,
    thread: thread::JoinHandle<()>,
}
impl MuseBackend {
    fn request(&self, cmd: Command) {
        let _ = self.requests.send((self.generation, cmd));
    }
    fn stop(&mut self) {
        self.generation = self.generation.wrapping_add(1);
        self.cancel.send_replace(self.generation);
        self.approval = None;
    }
}

// SAFETY contract for muse_ffi.h: all calls are serialized on the UI thread.
// A non-null backend comes from muse_create and is destroyed exactly once.
// String and slice arguments remain valid for the duration of one call only.
#[no_mangle]
pub extern "C" fn muse_create() -> *mut MuseBackend {
    let (requests, rx) = mpsc::unbounded_channel();
    let (cancel, watch) = watch::channel(0);
    let (reports, events) = events::channel();
    let Ok(rt) = tokio::runtime::Builder::new_current_thread()
        .enable_all()
        .build()
    else {
        return ptr::null_mut();
    };
    let Ok(thread) = thread::Builder::new()
        .name("nbtv-muse".into())
        .spawn(move || {
            rt.block_on(worker(rx, watch, reports));
            rt.shutdown_timeout(std::time::Duration::from_millis(500));
        })
    else {
        return ptr::null_mut();
    };
    Box::into_raw(Box::new(MuseBackend {
        requests,
        cancel,
        events,
        approval: None,
        generation: 0,
        thread,
    }))
}
#[no_mangle]
unsafe extern "C" fn muse_destroy(b: *mut MuseBackend) {
    if b.is_null() {
        return;
    }
    let mut b = Box::from_raw(b);
    b.stop();
    drop(b.requests);
    let _ = b.thread.join();
}
#[no_mangle]
unsafe extern "C" fn muse_inspect(b: *mut MuseBackend) {
    if let Some(b) = b.as_ref() {
        b.request(Command::Inspect)
    }
}
#[no_mangle]
unsafe extern "C" fn muse_accept(b: *mut MuseBackend) {
    if let Some(b) = b.as_ref() {
        b.request(Command::Accept)
    }
}
#[no_mangle]
unsafe extern "C" fn muse_unpair(b: *mut MuseBackend) {
    if let Some(b) = b.as_mut() {
        b.stop();
        b.request(Command::Unpair)
    }
}
#[no_mangle]
unsafe extern "C" fn muse_cancel(b: *mut MuseBackend) {
    if let Some(b) = b.as_mut() {
        b.stop()
    }
}
#[no_mangle]
unsafe extern "C" fn muse_pair(b: *mut MuseBackend, token: *const c_char) {
    if let Some(b) = b.as_mut() {
        let (approve, rx) = oneshot::channel();
        let token = if token.is_null() {
            ""
        } else {
            CStr::from_ptr(token).to_str().unwrap_or_default()
        };
        b.approval = Some(approve);
        b.request(Command::Pair(Zeroizing::new(token.into()), rx));
    }
}
#[no_mangle]
unsafe extern "C" fn muse_approve(b: *mut MuseBackend) {
    if let Some(tx) = b.as_mut().and_then(|b| b.approval.take()) {
        let _ = tx.send(());
    }
}
#[no_mangle]
unsafe extern "C" fn muse_send(
    b: *mut MuseBackend,
    text: *const c_char,
    png: *const u8,
    size: usize,
) {
    if let Some(b) = b.as_ref() {
        if text.is_null() || size > 2 * 1024 * 1024 || (size > 0 && png.is_null()) {
            b.request(Command::Invalid);
            return;
        }
        let msg = CStr::from_ptr(text).to_string_lossy().into_owned();
        let image = (size > 0).then(|| std::slice::from_raw_parts(png, size).to_vec());
        b.request(Command::Send(msg, image));
    }
}
#[no_mangle]
unsafe extern "C" fn muse_poll(
    b: *mut MuseBackend,
    device: *mut c_char,
    capacity: usize,
    tag: *mut c_char,
) -> i32 {
    let Some(b) = b.as_ref() else { return 0 };
    if !device.is_null() && capacity > 0 {
        *device = 0
    }
    if !tag.is_null() {
        *tag = 0
    }
    loop {
        match b.events.try_recv() {
            Ok((g, code, name, pairing)) if g == b.generation => {
                if !device.is_null() && capacity > 0 {
                    let n = name.len().min(capacity - 1);
                    ptr::copy_nonoverlapping(name.as_ptr(), device.cast::<u8>(), n);
                    *device.add(n) = 0;
                }
                if !tag.is_null() && pairing.len() == 64 {
                    ptr::copy_nonoverlapping(pairing.as_ptr(), tag.cast::<u8>(), 64);
                    *tag.add(64) = 0;
                }
                return code;
            }
            Ok(_) => continue,
            Err(events::TryRecvError::Empty) => return 0,
            Err(events::TryRecvError::Disconnected) => return -(Error::Storage as i32),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{Duration, Instant};

    #[test]
    fn pairing_tag_survives_restart_but_not_repairing_the_same_device() {
        let (reports, rx) = events::channel();
        let sender = Events {
            generation: 0,
            reports,
        };
        let session = uuid::Uuid::new_v4().to_string();
        let tag = |event, id: &str| {
            sender.paired(event, "gadget-000001", id);
            rx.recv().unwrap().3
        };
        let first = tag(Event::Paired, &session);
        assert_eq!(first.len(), 64);
        assert_eq!(first, tag(Event::Paired, &session));
        assert_eq!(first, tag(Event::Review, &session));
        assert_ne!(first, tag(Event::Paired, &uuid::Uuid::new_v4().to_string()));
    }

    fn next_event(handle: *mut MuseBackend) -> i32 {
        next_report(handle).0
    }

    fn next_report(handle: *mut MuseBackend) -> (i32, String) {
        let start = Instant::now();
        let mut tag = [0 as c_char; 65];
        loop {
            let event = unsafe { muse_poll(handle, ptr::null_mut(), 0, tag.as_mut_ptr()) };
            if event != 0 {
                let pairing = unsafe { CStr::from_ptr(tag.as_ptr()) };
                return (event, pairing.to_str().unwrap().to_owned());
            }
            assert!(start.elapsed() < Duration::from_secs(10));
            thread::sleep(Duration::from_millis(2));
        }
    }

    #[test]
    fn ffi_rejects_out_of_order_commands_and_discards_stale_events() {
        unsafe {
            let handle = muse_create();
            assert!(!handle.is_null());
            assert_eq!(muse_poll(handle, ptr::null_mut(), 0, ptr::null_mut()), 0);
            muse_accept(handle);
            assert_eq!(next_event(handle), -(Error::Cancelled as i32));
            muse_send(handle, c"test".as_ptr(), ptr::null(), 0);
            assert_eq!(next_event(handle), -(Error::Cancelled as i32));
            muse_pair(handle, c"invalid".as_ptr());
            muse_cancel(handle);
            muse_send(handle, c"test".as_ptr(), ptr::null(), 1);
            assert_eq!(next_event(handle), -(Error::Rejected as i32));
            muse_destroy(handle);
        }
    }

    #[cfg(any(target_os = "windows", target_os = "linux"))]
    #[cfg_attr(target_os = "linux", ignore = "requires isolated Secret Service")]
    #[test]
    fn os_vault_lifecycle() {
        // A fresh temporary DPAPI file or a test-only attribute set on a
        // private D-Bus session. Never address a player's credential item.
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let mut saved = Credentials {
            device_id: "gadget-000001".into(),
            session_id: uuid::Uuid::new_v4().to_string(),
            api_url: String::new(),
            noise_host: String::new(),
            access_token: "mock".into(),
            refresh_token: "mock".into(),
            preferred_vm_id: None,
            sdk_token: "fixture".into(),
            refresh_hold_until: 0,
        };
        unsafe {
            let handle = muse_create();
            assert!(!handle.is_null());
            muse_inspect(handle);
            assert_eq!(next_event(handle), Event::Unpaired as i32);
            muse_accept(handle);
            assert_eq!(next_event(handle), Event::Accepted as i32);
            muse_pair(handle, c"invalid".as_ptr());
            assert_eq!(next_event(handle), -(Error::Token as i32));
            muse_destroy(handle);
        }
        rt.block_on(async {
            vault::add(&saved).await.unwrap();
            assert!(vault::add(&saved).await.is_err());
            // A second copy must not overwrite newer credentials.
            let stale = saved.clone();
            saved.access_token = "updated".into();
            vault::update(&stale, &saved).await.unwrap();
            assert!(vault::update(&stale, &stale).await.is_err());
            assert_eq!(
                vault::load()
                    .await
                    .unwrap()
                    .unwrap()
                    .credentials
                    .access_token,
                "updated"
            );
            assert!(vault::remove("another-pairing").await.is_err());
        });
        unsafe {
            let handle = muse_create();
            assert!(!handle.is_null());
            muse_inspect(handle);
            let (event, pairing) = next_report(handle);
            assert_eq!(event, Event::Paired as i32);
            assert_eq!(pairing.len(), 64);
            assert!(pairing.bytes().all(|c| c.is_ascii_hexdigit()));
            muse_destroy(handle);
            let handle = muse_create();
            assert!(!handle.is_null());
            muse_inspect(handle);
            assert_eq!(next_report(handle), (Event::Paired as i32, pairing));
            // Closing the window immediately must not cancel a confirmed removal.
            muse_unpair(handle);
            muse_destroy(handle);
            let reopened = muse_create();
            assert!(!reopened.is_null());
            muse_inspect(reopened);
            assert_eq!(
                next_report(reopened),
                (Event::Unpaired as i32, String::new())
            );
            muse_destroy(reopened);
        }
        assert!(rt.block_on(vault::update(&saved, &saved)).is_err());
        assert!(rt.block_on(vault::load()).unwrap().is_none());
    }
}
