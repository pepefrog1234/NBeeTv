// WinRT owns the GAP name. Advertising a discoverable, connectable GATT
// service publishes the setup UUID with the system's Bluetooth name.
// BluetoothLEAdvertisementPublisher reserves AD types 0x08 and 0x09.
use super::{Notifications, PhoneWrites};
use std::{marker::PhantomData, rc::Rc, sync::Arc};
use tokio::sync::{mpsc, Notify};
use windows::{
    core::{Error, Result, GUID, HSTRING},
    Devices::Bluetooth::{BluetoothAdapter, BluetoothError, GenericAttributeProfile::*},
    Foundation::{Deferral, TypedEventHandler},
    Storage::Streams::{DataReader, DataWriter, IBuffer},
    Win32::System::WinRT::{RoInitialize, RoUninitialize, RO_INIT_MULTITHREADED},
};

const SERVICE: GUID = GUID::from_u128(0x7fdd3d1c_38ea_46cf_8b46_314ecf5f240c);
const RX: GUID = GUID::from_u128(0x4d593029_28a2_4a6e_a1f0_3c2d5e8f9b01);
const TX: GUID = GUID::from_u128(0xd75dc4ca_7b2b_4e9c_8f0a_1d2e3f4a5b6c);

// Pairing runs on a dedicated single-thread runtime. Make the future !Send
// so that the matching RoUninitialize always runs on the same thread.
struct Apartment(PhantomData<Rc<()>>);
impl Drop for Apartment {
    fn drop(&mut self) {
        unsafe { RoUninitialize() }
    }
}

struct Deferred(Deferral);
impl Drop for Deferred {
    fn drop(&mut self) {
        let _ = self.0.Complete();
    }
}

enum Event {
    Read(GattReadRequestedEventArgs, Deferred),
    Write(GattWriteRequestedEventArgs, Deferred),
    Subscribers,
}

// Keep the characteristics alive for exactly one pairing window. Explicitly
// revoke events on cancellation even if WinRT retains an outstanding request.
struct Registration<'a> {
    service: &'a GattServiceProvider,
    rx: &'a GattLocalCharacteristic,
    tx: &'a GattLocalCharacteristic,
    write: i64,
    read: i64,
    subscriptions: i64,
    status: i64,
}
impl Drop for Registration<'_> {
    fn drop(&mut self) {
        let _ = self.service.StopAdvertising();
        let _ = self.service.RemoveAdvertisementStatusChanged(self.status);
        let _ = self.rx.RemoveWriteRequested(self.write);
        let _ = self.tx.RemoveReadRequested(self.read);
        let _ = self.tx.RemoveSubscribedClientsChanged(self.subscriptions);
    }
}

async fn characteristic(
    service: &GattServiceProvider,
    uuid: GUID,
    props: GattCharacteristicProperties,
) -> Result<GattLocalCharacteristic> {
    let p = GattLocalCharacteristicParameters::new()?;
    p.SetCharacteristicProperties(props)?;
    p.SetReadProtectionLevel(GattProtectionLevel::Plain)?;
    p.SetWriteProtectionLevel(GattProtectionLevel::Plain)?;
    let r = service
        .Service()?
        .CreateCharacteristicAsync(uuid, &p)?
        .await?;
    if r.Error()? != BluetoothError::Success {
        return Err(Error::empty());
    }
    r.Characteristic()
}

fn buffer(data: &[u8]) -> Result<IBuffer> {
    let writer = DataWriter::new()?;
    writer.WriteBytes(data)?;
    writer.DetachBuffer()
}

// The callbacks never wait for a phone, the UI, or a future. Keep WinRT
// deferrals until requests have been processed in order by the worker.
#[derive(Clone)]
struct Events(mpsc::Sender<Event>, Arc<Notify>);
impl Events {
    fn post(&self, event: Event) {
        if self.0.try_send(event).is_err() {
            self.1.notify_one();
        }
    }
}

pub(super) async fn serve(
    _name: String,
    incoming: PhoneWrites,
    mut outgoing: Notifications,
) -> Result<()> {
    unsafe { RoInitialize(RO_INIT_MULTITHREADED)? };
    let _apartment = Apartment(PhantomData);
    let adapter = BluetoothAdapter::GetDefaultAsync()?.await?;
    if !adapter.IsPeripheralRoleSupported()? {
        return Err(Error::empty());
    }
    let result = GattServiceProvider::CreateAsync(SERVICE)?.await?;
    if result.Error()? != BluetoothError::Success {
        return Err(Error::empty());
    }
    let service = result.ServiceProvider()?;
    use GattCharacteristicProperties as P;
    let rx = characteristic(&service, RX, P::Write | P::WriteWithoutResponse).await?;
    let tx = characteristic(&service, TX, P::Read | P::Notify).await?;

    let (sender, mut events) = mpsc::channel(128);
    let failed = Arc::new(Notify::new());
    let write = Events(sender, failed.clone());
    let read = write.clone();
    let subs = write.clone();
    let abort = failed.clone();
    let write_token = rx.WriteRequested(
        &TypedEventHandler::<_, GattWriteRequestedEventArgs>::new(move |_, args| {
            let args = args.ok()?;
            write.post(Event::Write(args.clone(), Deferred(args.GetDeferral()?)));
            Ok(())
        }),
    )?;
    let read_token = tx.ReadRequested(&TypedEventHandler::<_, GattReadRequestedEventArgs>::new(
        move |_, args| {
            let args = args.ok()?;
            read.post(Event::Read(args.clone(), Deferred(args.GetDeferral()?)));
            Ok(())
        },
    ))?;
    let subscriptions = tx.SubscribedClientsChanged(&TypedEventHandler::new(move |_, _| {
        subs.post(Event::Subscribers);
        Ok(())
    }))?;
    let status = service.AdvertisementStatusChanged(&TypedEventHandler::<
        _,
        GattServiceProviderAdvertisementStatusChangedEventArgs,
    >::new(move |_, args| {
        use GattServiceProviderAdvertisementStatus as Status;
        if matches!(args.ok()?.Status()?, Status::Aborted | Status::Stopped) {
            abort.notify_one();
        }
        Ok(())
    }))?;
    let _registration = Registration {
        service: &service,
        rx: &rx,
        tx: &tx,
        write: write_token,
        read: read_token,
        subscriptions,
        status,
    };
    let adv = GattServiceProviderAdvertisingParameters::new()?;
    adv.SetIsConnectable(true)?;
    adv.SetIsDiscoverable(true)?;
    service.StartAdvertisingWithParameters(&adv)?;

    let mut owner: Option<HSTRING> = None;
    let mut client: Option<GattSubscribedClient> = None;
    let mut last = Vec::<u8>::new();
    let mut pending: Option<Vec<u8>> = None;
    loop {
        tokio::select! {
            _ = failed.notified() => return Err(Error::empty()),
            packet = outgoing.recv(), if pending.is_none() => {
                let Some(packet) = packet else { return Ok(()) };
                pending = Some(packet);
            }
            event = events.recv() => match event.ok_or_else(Error::empty)? {
                Event::Subscribers => {
                    // Never broadcast a reply to all clients or migrate an
                    // in-progress handshake to a replacement central.
                    let list = tx.SubscribedClients()?;
                    if list.Size()? != 1 {
                        return Err(Error::empty());
                    }
                    let sub = list.GetAt(0)?;
                    let id = sub.Session()?.DeviceId()?.Id()?;
                    if id.is_empty() || owner.as_ref().is_some_and(|p| p != &id) {
                        return Err(Error::empty());
                    }
                    owner = Some(id);
                    client = Some(sub);
                }
                Event::Read(args, _guard) => {
                    let request = args.GetRequestAsync()?.await?;
                    let id = args.Session()?.DeviceId()?.Id()?;
                    if owner.as_ref().is_some_and(|p| p != &id) {
                        request.RespondWithProtocolError(0x02)?;
                    } else if let Some(bytes) = last.get(request.Offset()? as usize..) {
                        request.RespondWithValue(&buffer(bytes)?)?;
                    } else {
                        request.RespondWithProtocolError(0x07)?;
                    }
                }
                Event::Write(args, _guard) => {
                    let request = args.GetRequestAsync()?.await?;
                    let session = args.Session()?;
                    let id = session.DeviceId()?.Id()?;
                    let respond = request.Option()? == GattWriteOption::WriteWithResponse;
                    if id.is_empty() || owner.as_ref().is_some_and(|p| p != &id) || request.Offset()? != 0 {
                        if respond { request.RespondWithProtocolError(0x03)?; }
                        continue;
                    }
                    owner = Some(id);
                    let value = request.Value()?;
                    let len = value.Length()? as usize;
                    if !(1..=512).contains(&len) {
                        if respond { request.RespondWithProtocolError(0x0d)?; }
                        continue;
                    }
                    let mut data = vec![0; len];
                    DataReader::FromBuffer(&value)?.ReadBytes(&mut data)?;
                    let limit = match &client {
                        Some(c) => c.MaxNotificationSize()?,
                        None => session.MaxPduSize()?.saturating_sub(3),
                    }.max(20);
                    incoming.try_send((data, limit as usize)).map_err(|_| Error::empty())?;
                    if respond { request.Respond()?; }
                }
            },
        }
        if let (Some(c), Some(bytes)) = (&client, &pending) {
            if bytes.len() > c.MaxNotificationSize()? as usize {
                return Err(Error::empty());
            }
            let receipt = tx
                .NotifyValueForSubscribedClientAsync(&buffer(bytes)?, c)?
                .await?;
            if receipt.Status()? != GattCommunicationStatus::Success {
                return Err(Error::empty());
            }
            last = pending.take().ok_or_else(Error::empty)?;
        }
    }
}
