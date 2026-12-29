//! One authenticated WebSocket and one Noise XX session per /chat/stream request.
use super::{safe, wire, Error, Url, Vm, NOISE_HOST, USER_AGENT};
use futures_util::{SinkExt, StreamExt};
use snow::{Builder, HandshakeState, TransportState};
use tokio::io::{AsyncRead, AsyncWrite};
use tokio::time::{timeout, Duration};
use tokio_tungstenite::{
    connect_async_with_config,
    tungstenite::{
        client::IntoClientRequest,
        handshake::client::Request,
        http::{header, HeaderValue},
        protocol::WebSocketConfig,
        Bytes, Error as WsError, Message,
    },
    WebSocketStream,
};

const PROTOCOL: &str = "Noise_XX_25519_AESGCM_SHA256";
const MAX_PACKET: usize = u16::MAX as usize;

fn upgrade(vm: &Vm) -> Result<Request, Error> {
    if !safe(&vm.id) || vm.id.len() > 64 || !safe(&vm.auth) {
        return Err(Error::Credentials);
    }
    let mut url = Url::parse(&format!("wss://{NOISE_HOST}/v1/noise")).map_err(|_| Error::Server)?;
    url.query_pairs_mut().append_pair("vm_id", &vm.id);
    let mut request = url
        .as_str()
        .into_client_request()
        .map_err(|_| Error::Server)?;
    let mut bearer =
        HeaderValue::from_str(&format!("Bearer {}", vm.auth)).map_err(|_| Error::Credentials)?;
    bearer.set_sensitive(true);
    request.headers_mut().insert(header::AUTHORIZATION, bearer);
    request
        .headers_mut()
        .insert(header::USER_AGENT, HeaderValue::from_static(USER_AGENT));
    Ok(request)
}

fn upgrade_error(error: WsError) -> Error {
    match error {
        WsError::Http(response) => match response.status().as_u16() {
            502..=504 => Error::Sleeping,
            401 | 403 => Error::Token,
            _ => Error::Server,
        },
        _ => Error::Network,
    }
}

async fn binary<S: AsyncRead + AsyncWrite + Unpin>(
    ws: &mut WebSocketStream<S>,
) -> Result<Bytes, Error> {
    loop {
        match ws.next().await {
            Some(Ok(Message::Binary(packet))) => return Ok(packet),
            Some(Ok(Message::Ping(_) | Message::Pong(_))) => continue,
            _ => return Err(Error::Server),
        }
    }
}

fn initiator() -> Result<HandshakeState, snow::Error> {
    let builder = Builder::new(PROTOCOL.parse()?);
    let key = builder.generate_keypair()?;
    builder.local_private_key(&key.private)?.build_initiator()
}

async fn handshake<S: AsyncRead + AsyncWrite + Unpin>(
    ws: &mut WebSocketStream<S>,
) -> Result<TransportState, Error> {
    let mut state = initiator().map_err(|_| Error::Server)?;
    let mut packet = vec![0; MAX_PACKET];
    let n = state
        .write_message(&[], &mut packet)
        .map_err(|_| Error::Server)?;
    ws.send(Message::binary(packet[..n].to_vec()))
        .await
        .map_err(|_| Error::Network)?;
    let peer = binary(ws).await?;
    state
        .read_message(&peer, &mut packet)
        .map_err(|_| Error::Server)?;
    let n = state
        .write_message(&[], &mut packet)
        .map_err(|_| Error::Server)?;
    ws.send(Message::binary(packet[..n].to_vec()))
        .await
        .map_err(|_| Error::Network)?;
    state.into_transport_mode().map_err(|_| Error::Server)
}

async fn transfer<S: AsyncRead + AsyncWrite + Unpin>(
    ws: &mut WebSocketStream<S>,
    mut channel: TransportState,
    body: &[u8],
) -> Result<(), Error> {
    for frame in wire::upload(body) {
        let mut packet = vec![0; frame.len() + 16];
        let n = channel
            .write_message(&frame, &mut packet)
            .map_err(|_| Error::Uncertain)?;
        packet.truncate(n);
        ws.send(Message::binary(packet))
            .await
            .map_err(|_| Error::Uncertain)?;
    }
    let mut reply = wire::Reply::default();
    let mut plain = vec![0; MAX_PACKET];
    loop {
        let encrypted = binary(ws).await.map_err(|_| Error::Uncertain)?;
        let n = channel
            .read_message(&encrypted, &mut plain)
            .map_err(|_| Error::Uncertain)?;
        if reply.accept(&plain[..n])? {
            return Ok(());
        }
    }
}

pub(super) async fn send(vm: &Vm, body: &[u8]) -> Result<(), Error> {
    // The asynchronous client performs one upgrade only. Never follow redirects.
    let config = WebSocketConfig::default()
        .max_message_size(Some(MAX_PACKET))
        .max_frame_size(Some(MAX_PACKET));
    let (mut ws, channel) = timeout(Duration::from_secs(20), async {
        let (mut ws, _) = connect_async_with_config(upgrade(vm)?, Some(config), false)
            .await
            .map_err(upgrade_error)?;
        let channel = handshake(&mut ws).await?;
        Ok::<_, Error>((ws, channel))
    })
    .await
    .map_err(|_| Error::Timeout)??;
    // Past the handshake a request may have reached Muse. Never replay an uncertain send.
    let outcome = timeout(Duration::from_secs(60), transfer(&mut ws, channel, body))
        .await
        .map_err(|_| Error::Uncertain)?;
    let _ = timeout(Duration::from_millis(500), ws.close(None)).await;
    outcome
}

#[cfg(test)]
mod tests {
    use super::*;
    use base64::{engine::general_purpose::STANDARD, Engine};
    use tokio_tungstenite::tungstenite::protocol::Role;

    #[test]
    fn fixed_host_and_upgrade_statuses() {
        let request = upgrade(&Vm {
            id: "+&x?=".into(),
            auth: "fake".into(),
        })
        .unwrap();
        assert_eq!(
            request.uri().to_string(),
            "wss://hatch.metaaivm.com/v1/noise?vm_id=%2B%26x%3F%3D"
        );
        assert!(request.headers()[header::AUTHORIZATION].is_sensitive());
        let status = |code: u16| {
            let http = tokio_tungstenite::tungstenite::http::Response::builder()
                .status(code)
                .body(None)
                .unwrap();
            upgrade_error(WsError::Http(Box::new(http)))
        };
        assert_eq!(status(503), Error::Sleeping);
        assert_eq!(status(401), Error::Token);
        assert_eq!(status(302), Error::Server);
    }

    #[tokio::test]
    async fn offline_websocket_noise_and_ack() {
        // In-memory WebSockets only. No network socket or real credentials.
        let (client, server) = tokio::io::duplex(4096);
        let send = async {
            let mut ws = WebSocketStream::from_raw_socket(client, Role::Client, None).await;
            let channel = handshake(&mut ws).await.unwrap();
            transfer(&mut ws, channel, b"test").await.unwrap();
        };
        let receive = async {
            let mut ws = WebSocketStream::from_raw_socket(server, Role::Server, None).await;
            let builder = Builder::new(PROTOCOL.parse().unwrap());
            let key = builder.generate_keypair().unwrap();
            let mut responder = builder
                .local_private_key(&key.private)
                .unwrap()
                .build_responder()
                .unwrap();
            let mut buf = vec![0; MAX_PACKET];
            let first = binary(&mut ws).await.unwrap();
            assert_eq!(first.len(), 32);
            responder.read_message(&first, &mut buf).unwrap();
            let n = responder.write_message(b"synthetic", &mut buf).unwrap();
            ws.send(Message::binary(buf[..n].to_vec())).await.unwrap();
            let third = binary(&mut ws).await.unwrap();
            assert_eq!(third.len(), 64);
            responder.read_message(&third, &mut buf).unwrap();
            let mut noise = responder.into_transport_mode().unwrap();
            let chat = binary(&mut ws).await.unwrap();
            let n = noise.read_message(&chat, &mut buf).unwrap();
            assert!(buf[..n].windows(4).any(|s| s == b"test"));
            for frame in [
                "CCoYASIWChQIARoQCMgBGgt7InJlc3VsdCI6ew==",
                "CCoYASIdChsIASIXChMibWVzc2FnZV9pZCI6Im9rIn19EAE=",
            ] {
                let n = noise
                    .write_message(&STANDARD.decode(frame).unwrap(), &mut buf)
                    .unwrap();
                ws.send(Message::binary(buf[..n].to_vec())).await.unwrap();
            }
        };
        timeout(Duration::from_secs(5), async {
            tokio::join!(send, receive);
        })
        .await
        .unwrap();
    }
}
