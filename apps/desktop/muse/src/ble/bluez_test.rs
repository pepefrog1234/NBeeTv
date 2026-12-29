// Exercise the real D-Bus interfaces against a private, synthetic BlueZ
// service. Neither the system nor the user's session bus is involved.
use super::*;
use std::{
    io::{BufRead, BufReader},
    process::{Child, Command, Stdio},
    time::Duration,
};
use tokio::sync::mpsc;
use zbus::connection::Builder;

const ADAPTER: &str = "/org/bluez/hci0";
const CHAR: &str = "org.bluez.GattCharacteristic1";

struct Radio;
#[interface(name = "org.bluez.Adapter1")]
impl Radio {
    #[zbus(property)]
    fn powered(&self) -> bool {
        true
    }
}
struct Gatt;
#[interface(name = "org.bluez.GattManager1")]
impl Gatt {
    fn register_application(&self, path: ObjectPath<'_>, _opts: Options) {
        assert_eq!(path.as_str(), APP);
    }
}
struct Advertising(mpsc::Sender<(bool, String)>);
#[interface(name = "org.bluez.LEAdvertisingManager1")]
impl Advertising {
    #[zbus(property)]
    fn supported_instances(&self) -> u8 {
        1
    }
    fn register_advertisement(
        &self,
        path: ObjectPath<'_>,
        _opts: Options,
        #[zbus(header)] h: Header<'_>,
    ) {
        assert_eq!(path.as_str(), AD);
        self.0
            .try_send((true, h.sender().unwrap().to_string()))
            .unwrap();
    }
    fn unregister_advertisement(&self, path: ObjectPath<'_>, #[zbus(header)] h: Header<'_>) {
        assert_eq!(path.as_str(), AD);
        self.0
            .try_send((false, h.sender().unwrap().to_string()))
            .unwrap();
    }
}

struct Daemon(Child);
impl Drop for Daemon {
    fn drop(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

#[tokio::test]
#[ignore = "requires dbus-daemon"]
async fn mock_bluez() {
    let mut daemon = Daemon(
        Command::new("dbus-daemon")
            .args([
                "--session",
                "--nofork",
                "--address=unix:tmpdir=/tmp",
                "--print-address=1",
            ])
            .stdout(Stdio::piped())
            .spawn()
            .unwrap(),
    );
    let pipe = daemon.0.stdout.take().unwrap();
    let address = BufReader::new(pipe).lines().next().unwrap().unwrap();
    assert!(address.starts_with("unix:"));
    tokio::time::timeout(Duration::from_secs(10), exercise(&address))
        .await
        .unwrap()
        .unwrap();
}

async fn exercise(address: &str) -> Result<()> {
    let bus = Builder::address(address).build().await?;
    let (publisher, mut events) = mpsc::channel(8);
    bus.object_server().at(ADAPTER, Radio).await?;
    bus.object_server().at(ADAPTER, Gatt).await?;
    bus.object_server()
        .at(ADAPTER, Advertising(publisher))
        .await?;
    bus.object_server().at("/", fdo::ObjectManager).await?;
    bus.request_name(BLUEZ).await?;
    let dbus = fdo::DBusProxy::new(&bus).await?;

    for cancel in [false, true] {
        let (phone, mut writes) = mpsc::channel(8);
        let (notify, replies) = mpsc::channel(8);
        let app = Builder::address(address).build().await?;
        let server = tokio::spawn(serve_on(app, "MuseGadgetABCDEF".into(), phone, replies));
        let (on, owner) = events.recv().await.unwrap();
        assert!(on);
        if cancel {
            server.abort();
            assert!(server.await.unwrap_err().is_cancelled());
        } else {
            let dest = Some(owner.as_str());
            let reply = bus
                .call_method(
                    dest,
                    AD,
                    Some("org.freedesktop.DBus.Properties"),
                    "GetAll",
                    &("org.bluez.LEAdvertisement1",),
                )
                .await?;
            let adv: Options = reply.body().deserialize()?;
            assert_eq!(*adv["LocalName"], Variant::from("MuseGadgetABCDEF"));
            assert_eq!(*adv["Type"], Variant::from("peripheral"));
            assert_eq!(*adv["ServiceUUIDs"], Variant::from(vec![SERVICE_UUID]));

            let tree = fdo::ObjectManagerProxy::builder(&bus)
                .destination(owner.as_str())
                .path(APP)
                .build()
                .await?
                .get_managed_objects()
                .await?;
            assert_eq!(tree.len(), 3);
            assert_eq!(
                *tree[&ObjectPath::try_from(RX)?][CHAR]["UUID"],
                Variant::from(RX_UUID)
            );
            assert_eq!(
                *tree[&ObjectPath::try_from(TX)?][CHAR]["UUID"],
                Variant::from(TX_UUID)
            );

            let rogue = Builder::address(address).build().await?;
            assert!(rogue
                .call_method(dest, TX, Some(CHAR), "StartNotify", &())
                .await
                .is_err());
            bus.call_method(dest, TX, Some(CHAR), "StartNotify", &())
                .await?;
            assert_eq!(events.recv().await.unwrap(), (false, owner.clone()));
            let packet = |device, offset| {
                (
                    vec![1u8, 2, 3],
                    HashMap::from([
                        (
                            "device",
                            Variant::from(ObjectPath::from_static_str_unchecked(device)),
                        ),
                        ("offset", Variant::from(offset)),
                        ("mtu", Variant::from(247u16)),
                    ]),
                )
            };
            let valid = packet("/org/bluez/hci0/dev_01", 0u16);
            let other = packet("/org/bluez/hci0/dev_02", 0u16);
            let tail = packet("/org/bluez/hci0/dev_01", 2u16);
            assert!(rogue
                .call_method(dest, RX, Some(CHAR), "WriteValue", &other)
                .await
                .is_err());
            bus.call_method(dest, RX, Some(CHAR), "WriteValue", &valid)
                .await?;
            assert_eq!(writes.recv().await.unwrap(), (vec![1, 2, 3], 244));
            for invalid in [&other, &tail] {
                assert!(bus
                    .call_method(dest, RX, Some(CHAR), "WriteValue", invalid)
                    .await
                    .is_err());
            }

            let mut stream = zbus::MessageStream::from(&bus);
            notify.send(vec![7, 8, 9]).await.unwrap();
            loop {
                let msg = stream.next().await.unwrap()?;
                if msg
                    .header()
                    .member()
                    .is_some_and(|m| m.as_str() == "PropertiesChanged")
                {
                    let (_, v, _): (String, Options, Vec<String>) = msg.body().deserialize()?;
                    assert_eq!(*v["Value"], Variant::from(vec![7u8, 8, 9]));
                    break;
                }
            }
            assert!(bus
                .call_method(dest, TX, Some(CHAR), "ReadValue", &(&other.1,))
                .await
                .is_err());
            let reply = bus
                .call_method(dest, TX, Some(CHAR), "ReadValue", &(&tail.1,))
                .await?;
            assert_eq!(reply.body().deserialize::<Vec<u8>>()?, vec![9]);
            bus.call_method(dest, TX, Some(CHAR), "StopNotify", &())
                .await?;
            assert!(server.await.unwrap().is_err());
        }
        // BlueZ registration lifetime is tied to this unique bus name.
        while dbus.name_has_owner(owner.as_str().try_into()?).await? {
            tokio::time::sleep(Duration::from_millis(10)).await;
        }
    }
    Ok(())
}
