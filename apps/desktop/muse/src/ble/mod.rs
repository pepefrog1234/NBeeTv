// Bluetooth is opened only for a user-initiated pairing window. Each OS
// transport owns its registrations, including when its future is cancelled.
use tokio::sync::mpsc;

#[cfg(target_os = "linux")]
#[path = "bluez.rs"]
mod platform;
#[cfg(target_os = "windows")]
#[path = "winrt.rs"]
mod platform;

type PhoneWrites = mpsc::Sender<(Vec<u8>, usize)>;
type Notifications = mpsc::Receiver<Vec<u8>>;

pub async fn run(name: String, incoming: PhoneWrites, outgoing: Notifications) -> Result<(), ()> {
    #[cfg(any(target_os = "linux", target_os = "windows"))]
    return platform::serve(name, incoming, outgoing)
        .await
        .map_err(|_| ());
    #[cfg(not(any(target_os = "linux", target_os = "windows")))]
    {
        let _ = (name, incoming, outgoing);
        Err(())
    }
}
