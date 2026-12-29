//! A single outbound Muse notification. Every network operation here is driven by
//! pairing, a TEST action or a newly received picture. No timer renews credentials.
mod channel;
mod wire;

use crate::{vault, Credentials, Error};
use reqwest::{Client, Url};
use serde_json::{json, Value};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

const USER_AGENT: &str = if cfg!(windows) {
    "NBeeTV-Muse/1.0 (Windows)"
} else {
    "NBeeTV-Muse/1.0 (Linux)"
};
const NOISE_HOST: &str = "hatch.metaaivm.com";

pub async fn verify(c: &mut Credentials) -> Result<(), Error> {
    c.preferred_vm_id = Some(vm(&mut Live, c).await?.id);
    Ok(())
}

pub async fn deliver(c: &mut Credentials, text: &str, image: Option<&[u8]>) -> Result<(), Error> {
    let body = wire::chat(&c.device_id, &c.session_id, text, image)?;
    notify(&mut Live, c, &body, Duration::from_secs(6)).await
}

struct Vm {
    id: String,
    auth: String,
}

// The offline tests substitute all three side effects together.
trait Backend {
    async fn request(
        &mut self,
        url: String,
        token: &str,
        body: Option<Value>,
    ) -> Result<(u16, Vec<u8>), Error>;
    async fn post(&mut self, vm: &Vm, body: &[u8]) -> Result<(), Error>;
    async fn save(&mut self, prior: &Credentials, c: &Credentials) -> Result<(), Error>;
}

struct Live;

fn network_error(e: reqwest::Error) -> Error {
    if e.is_timeout() {
        Error::Timeout
    } else {
        Error::Network
    }
}

impl Backend for Live {
    async fn request(
        &mut self,
        url: String,
        token: &str,
        body: Option<Value>,
    ) -> Result<(u16, Vec<u8>), Error> {
        let client = Client::builder()
            .https_only(true)
            .no_proxy()
            .redirect(reqwest::redirect::Policy::none())
            .retry(reqwest::retry::never())
            .user_agent(USER_AGENT)
            .timeout(Duration::from_secs(18))
            .build()
            .map_err(network_error)?;
        let request = match body {
            Some(data) => client.post(url).json(&data),
            None => client.get(url),
        };
        let mut response = request
            .bearer_auth(token)
            .header("X-API-Version", "1.0.0")
            .send()
            .await
            .map_err(network_error)?;
        let status = response.status().as_u16();
        let mut data = Vec::new();
        while let Some(chunk) = response.chunk().await.map_err(network_error)? {
            if data.len() + chunk.len() > 1024 * 1024 {
                return Err(Error::Server);
            }
            data.extend_from_slice(&chunk);
        }
        Ok((status, data))
    }

    async fn post(&mut self, vm: &Vm, body: &[u8]) -> Result<(), Error> {
        channel::send(vm, body).await
    }

    async fn save(&mut self, prior: &Credentials, c: &Credentials) -> Result<(), Error> {
        vault::update(prior, c).await
    }
}

fn safe(s: &str) -> bool {
    (1..=32768).contains(&s.len()) && s.bytes().all(|v| v.is_ascii_graphic())
}

async fn call(
    service: &mut impl Backend,
    c: &Credentials,
    path: &str,
    token: &str,
    body: Option<Value>,
) -> Result<(u16, Vec<u8>), Error> {
    // Neither a Bluetooth packet nor a VM-supplied URL may choose a bearer destination.
    let root = match c.api_url.as_str() {
        "" | "https://api.muse.ai" => "https://api.muse.ai",
        "https://hatch-api.meta.ai" => "https://hatch-api.meta.ai",
        _ => return Err(Error::Credentials),
    };
    if !matches!(c.noise_host.as_str(), "" | NOISE_HOST) || !safe(token) {
        return Err(Error::Credentials);
    }
    service.request(format!("{root}{path}"), token, body).await
}

async fn vm(service: &mut impl Backend, c: &Credentials) -> Result<Vm, Error> {
    let (code, data) = call(service, c, "/fetch_vms", &c.access_token, None).await?;
    match code {
        401 => return Err(Error::Token),
        200 => {}
        _ => return Err(Error::Server),
    }
    let response: Value = serde_json::from_slice(&data).map_err(|_| Error::Server)?;
    let mut first = None;
    for row in response["vm_list"].as_array().ok_or(Error::Server)? {
        let Some(auth) = row["vm_auth_token"].as_str().filter(|s| safe(s)) else {
            continue;
        };
        let id = row["vm_id"]
            .as_str()
            .filter(|s| !s.is_empty())
            .map(str::to_owned)
            .or_else(|| {
                let raw = row["vm_ws_url"]
                    .as_str()
                    .or_else(|| row["vm_url"].as_str())?;
                let url = Url::parse(raw).ok()?;
                Some(url.host_str()?.split_once('.')?.0.to_owned())
            });
        let Some(id) = id.filter(|s| s.len() <= 64 && safe(s)) else {
            continue;
        };
        let candidate = Vm {
            id,
            auth: auth.to_owned(),
        };
        if let Some(pinned) = &c.preferred_vm_id {
            if *pinned == candidate.id {
                return Ok(candidate);
            }
        } else if row["default"] == true {
            return Ok(candidate);
        } else if first.is_none() {
            first = Some(candidate);
        }
    }
    // Losing the paired VM must not route a picture to a different conversation.
    first.ok_or(Error::Server)
}

async fn refresh(service: &mut impl Backend, c: &mut Credentials) -> Result<(), Error> {
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_err(|_| Error::Credentials)?
        .as_secs();
    let raw = c.refresh_token.rsplit(':').next().unwrap_or("");
    if now < c.refresh_hold_until || !safe(raw) || !safe(&c.sdk_token) {
        return Err(Error::Credentials);
    }
    // A cancelled refresh may already have spent the token. Persist the hold first.
    let prior = c.clone();
    c.refresh_hold_until = now + 300;
    service.save(&prior, c).await?;
    let body = json!({"device_id": c.device_id, "sdk_token": c.sdk_token});
    let (code, data) = call(
        service,
        c,
        "/device_token/refresh",
        &format!("hatch_refresh:{raw}"),
        Some(body),
    )
    .await?;
    if code != 200 {
        return Err(Error::Credentials);
    }
    let response: Value = serde_json::from_slice(&data).map_err(|_| Error::Credentials)?;
    let payload = response.get("payload").unwrap_or(&response);
    let token = |name: &str| {
        payload[name]
            .as_str()
            .filter(|s| safe(s))
            .map(str::to_owned)
            .ok_or(Error::Credentials)
    };
    let mut updated = c.clone();
    updated.access_token = token("access_token")?;
    updated.refresh_token = token("refresh_token")?;
    updated.refresh_hold_until = 0;
    service.save(c, &updated).await?;
    *c = updated;
    Ok(())
}

async fn notify(
    service: &mut impl Backend,
    c: &mut Credentials,
    body: &[u8],
    wake_delay: Duration,
) -> Result<(), Error> {
    let selected = match vm(service, c).await {
        Err(Error::Token) => {
            refresh(service, c).await?;
            vm(service, c).await?
        }
        other => other?,
    };
    if c.preferred_vm_id.is_none() {
        let prior = c.clone();
        c.preferred_vm_id = Some(selected.id.clone());
        service.save(&prior, c).await?;
    }
    match service.post(&selected, body).await {
        // Sleeping can only be returned before the WebSocket upgrade. In particular,
        // an uncertain message receipt never causes a second chat request.
        Err(Error::Sleeping) => {
            let wake = json!({"vm_id": selected.id});
            let (code, _) = call(service, c, "/vm/wake", &c.access_token, Some(wake)).await?;
            if !(200..300).contains(&code) {
                return Err(Error::Sleeping);
            }
            tokio::time::sleep(wake_delay).await;
            let fresh = vm(service, c).await?;
            if fresh.id != selected.id {
                return Err(Error::Server);
            }
            service.post(&fresh, body).await
        }
        other => other,
    }
}

#[cfg(test)]
mod tests;
