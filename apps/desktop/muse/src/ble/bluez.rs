// BlueZ peripheral for the Muse Gadget setup service. Like the official
// Linux SDK we publish the name, setup UUID and unpaired manufacturer flag.
// The pairing window gets its own D-Bus connection. BlueZ automatically
// removes all registrations when it closes, including on cancellation.
// No changes to the user's adapter name, power, pairing or daemon settings.
use super::{Notifications, PhoneWrites};
use futures_util::StreamExt;
use std::{
    collections::HashMap,
    sync::{Arc, Mutex},
};
use tokio::sync::Notify;
use zbus::{
    fdo, interface, message::Header, Connection, ObjectPath, OwnedObjectPath, OwnedVariant, Result,
    Variant,
};

const BLUEZ: &str = "org.bluez";
const GATT: &str = "org.bluez.GattManager1";
const ADVERTISING: &str = "org.bluez.LEAdvertisingManager1";
const APP: &str = "/org/nbeetv/setup";
const SERVICE: &str = "/org/nbeetv/setup/service0";
const RX: &str = "/org/nbeetv/setup/service0/char0";
const TX: &str = "/org/nbeetv/setup/service0/char1";
const AD: &str = "/org/nbeetv/advertisement0";
const SERVICE_UUID: &str = "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c";
const RX_UUID: &str = "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01";
const TX_UUID: &str = "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c";
type Options = HashMap<String, OwnedVariant>;

struct Advertisement {
    name: String,
    link: Arc<Link>,
}

#[interface(name = "org.bluez.LEAdvertisement1")]
impl Advertisement {
    #[zbus(property, name = "Type")]
    fn kind(&self) -> &str {
        "peripheral"
    }
    #[zbus(property)]
    fn local_name(&self) -> &str {
        &self.name
    }
    #[zbus(property, name = "ServiceUUIDs")]
    fn service_uuids(&self) -> Vec<&str> {
        vec![SERVICE_UUID]
    }
    #[zbus(property)]
    fn manufacturer_data(&self) -> HashMap<u16, Variant<'_>> {
        HashMap::from([(0xffff, Variant::from(vec![0u8]))])
    }
    fn release(&self, #[zbus(header)] header: Header<'_>) -> fdo::Result<()> {
        self.link.check(&header)?;
        self.link.released.notify_one();
        Ok(())
    }
}

struct Service;
#[interface(name = "org.bluez.GattService1")]
impl Service {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> &str {
        SERVICE_UUID
    }
    #[zbus(property)]
    fn primary(&self) -> bool {
        true
    }
}

struct Link {
    bluez: String,
    incoming: PhoneWrites,
    subscribed: Notify,
    released: Notify,
    stopped: Notify,
    peer: Mutex<Option<OwnedObjectPath>>,
    last: Mutex<Vec<u8>>,
}

fn denied() -> fdo::Error {
    fdo::Error::AccessDenied("Invalid BLE request".into())
}

impl Link {
    // A local process on the system bus is not entitled to write pairing
    // data. Trust only the BlueZ owner present at registration time.
    fn check(&self, header: &Header<'_>) -> fdo::Result<()> {
        if header.sender().map(|s| s.as_str()) != Some(&self.bluez) {
            return Err(denied());
        }
        Ok(())
    }

    fn authorize(&self, options: &mut Options, write: bool) -> fdo::Result<usize> {
        let device = OwnedObjectPath::try_from(options.remove("device").ok_or_else(denied)?)
            .map_err(|_| denied())?;
        let offset = options
            .get("offset")
            .map(u16::try_from)
            .transpose()
            .map_err(|_| denied())?
            .unwrap_or(0);
        let mut peer = self.peer.lock().map_err(|_| denied())?;
        if peer.as_ref().is_some_and(|current| current != &device) || (write && offset != 0) {
            return Err(denied());
        }
        if write {
            *peer = Some(device);
        }
        Ok(offset as usize)
    }
}

struct Characteristic {
    rx: bool,
    link: Arc<Link>,
}

// Keep ATT writes in order. None of these handlers wait on another D-Bus
// method, so they do not need a task per call.
#[interface(name = "org.bluez.GattCharacteristic1", spawn = false)]
impl Characteristic {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> &str {
        if self.rx {
            RX_UUID
        } else {
            TX_UUID
        }
    }
    #[zbus(property)]
    fn service(&self) -> ObjectPath<'static> {
        ObjectPath::from_static_str_unchecked(SERVICE)
    }
    #[zbus(property)]
    fn flags(&self) -> Vec<&str> {
        if self.rx {
            vec!["write", "write-without-response"]
        } else {
            vec!["read", "notify"]
        }
    }
    fn write_value(
        &self,
        value: Vec<u8>,
        mut options: Options,
        #[zbus(header)] header: Header<'_>,
    ) -> fdo::Result<()> {
        self.link.check(&header)?;
        if !self.rx || !(1..=512).contains(&value.len()) {
            return Err(denied());
        }
        self.link.authorize(&mut options, true)?;
        let mtu = options
            .get("mtu")
            .and_then(|val| u16::try_from(val).ok())
            .unwrap_or(23);
        let limit = mtu.clamp(23, 517) as usize - 3;
        self.link.incoming.try_send((value, limit)).map_err(|_| {
            self.link.stopped.notify_one();
            denied()
        })
    }
    fn read_value(
        &self,
        mut options: Options,
        #[zbus(header)] header: Header<'_>,
    ) -> fdo::Result<Vec<u8>> {
        self.link.check(&header)?;
        if self.rx {
            return Err(denied());
        }
        let offset = self.link.authorize(&mut options, false)?;
        let bytes = self.link.last.lock().map_err(|_| denied())?;
        Ok(bytes.get(offset..).ok_or_else(denied)?.to_vec())
    }
    fn start_notify(&self, #[zbus(header)] header: Header<'_>) -> fdo::Result<()> {
        self.link.check(&header)?;
        if self.rx {
            return Err(denied());
        }
        self.link.subscribed.notify_one();
        Ok(())
    }
    fn stop_notify(&self, #[zbus(header)] header: Header<'_>) -> fdo::Result<()> {
        self.link.check(&header)?;
        if self.rx {
            return Err(denied());
        }
        self.link.stopped.notify_one();
        Ok(())
    }
}

fn adapter(objects: fdo::ManagedObjects) -> Option<OwnedObjectPath> {
    objects
        .into_iter()
        .filter_map(|(path, interfaces)| {
            let radio = interfaces.get("org.bluez.Adapter1")?;
            let adv = interfaces.get(ADVERTISING)?;
            if interfaces.contains_key(GATT)
                && bool::try_from(radio.get("Powered")?).ok()?
                && adv
                    .get("SupportedInstances")
                    .and_then(|v| u8::try_from(v).ok())
                    != Some(0)
            {
                Some(path)
            } else {
                None
            }
        })
        .min_by(|a, b| a.as_str().cmp(b.as_str()))
}

pub(super) async fn serve(
    name: String,
    incoming: PhoneWrites,
    outgoing: Notifications,
) -> Result<()> {
    serve_on(Connection::system().await?, name, incoming, outgoing).await
}

async fn serve_on(
    bus: Connection,
    name: String,
    incoming: PhoneWrites,
    mut outgoing: Notifications,
) -> Result<()> {
    let dbus = fdo::DBusProxy::new(&bus).await?;
    let mut changed = dbus
        .receive_name_owner_changed_with_args(&[(0, BLUEZ)])
        .await?;
    let bluez = dbus.get_name_owner(BLUEZ.try_into()?).await?.to_string();
    let objects = fdo::ObjectManagerProxy::builder(&bus)
        .destination(bluez.as_str())
        .path("/")
        .build()
        .await?
        .get_managed_objects()
        .await?;
    let fail = || zbus::Error::Failure("Bluetooth unavailable".into());
    let path = adapter(objects).ok_or_else(fail)?;
    let link = Arc::new(Link {
        bluez: bluez.clone(),
        incoming,
        subscribed: Notify::new(),
        released: Notify::new(),
        stopped: Notify::new(),
        peer: Mutex::new(None),
        last: Mutex::new(Vec::new()),
    });

    let server = bus.object_server();
    server.at(SERVICE, Service).await?;
    server
        .at(
            RX,
            Characteristic {
                rx: true,
                link: link.clone(),
            },
        )
        .await?;
    server
        .at(
            TX,
            Characteristic {
                rx: false,
                link: link.clone(),
            },
        )
        .await?;
    server.at(APP, fdo::ObjectManager).await?;
    server
        .at(
            AD,
            Advertisement {
                name,
                link: link.clone(),
            },
        )
        .await?;
    for (iface, method, target) in [
        (GATT, "RegisterApplication", APP),
        (ADVERTISING, "RegisterAdvertisement", AD),
    ] {
        bus.call_method(
            Some(bluez.as_str()),
            path.as_str(),
            Some(iface),
            method,
            &(ObjectPath::try_from(target)?, Options::new()),
        )
        .await?;
    }
    let mut connected = false;
    let mut pending = None;
    loop {
        tokio::select! {
            _ = changed.next() => return Err(fail()),
            _ = bus.closed() => return Err(fail()),
            _ = link.stopped.notified() => return Err(fail()),
            _ = link.released.notified(), if !connected => return Err(fail()),
            _ = link.subscribed.notified(), if !connected => {
                // BlueZ keeps the existing GATT connection alive after
                // removing our advertisement. Don't invite another peer.
                bus.call_method(Some(bluez.as_str()), path.as_str(), Some(ADVERTISING),
                    "UnregisterAdvertisement", &(ObjectPath::try_from(AD)?,)).await?;
                connected = true;
            }
            packet = outgoing.recv(), if pending.is_none() => {
                let Some(packet) = packet else { return Ok(()) };
                pending = Some(packet);
            }
        }
        if connected {
            if let Some(bytes) = pending.take() {
                *link.last.lock().map_err(|_| fail())? = bytes.clone();
                let props = HashMap::from([("Value", Variant::from(bytes))]);
                bus.emit_signal(
                    Some(bluez.as_str()),
                    TX,
                    "org.freedesktop.DBus.Properties",
                    "PropertiesChanged",
                    &("org.bluez.GattCharacteristic1", props, Vec::<&str>::new()),
                )
                .await?;
            }
        }
    }
}

#[cfg(test)]
#[path = "bluez_test.rs"]
mod tests;
