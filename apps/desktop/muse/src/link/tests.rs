use super::*;
use std::collections::VecDeque;

fn credentials() -> Credentials {
    Credentials {
        access_token: "old".into(),
        refresh_token: "hatch_refresh:renew".into(),
        device_id: "dev".into(),
        api_url: String::new(),
        noise_host: String::new(),
        preferred_vm_id: Some("paired".into()),
        sdk_token: "sdk".into(),
        session_id: "side".into(),
        refresh_hold_until: 0,
    }
}

#[derive(Default)]
struct Fake {
    calls: Vec<String>,
    outcomes: VecDeque<Result<(), Error>>,
    hold: bool,
    fail_refresh: bool,
}

impl Backend for Fake {
    async fn request(
        &mut self,
        url: String,
        token: &str,
        body: Option<Value>,
    ) -> Result<(u16, Vec<u8>), Error> {
        let path = url.strip_prefix("https://api.muse.ai").unwrap();
        self.calls.push(path.into());
        let data = match path {
            "/fetch_vms" if token == "old" => return Ok((401, Vec::new())),
            "/fetch_vms" => json!({"vm_list":[
                {"vm_id":"other","default":true,"vm_auth_token":"b"},
                {"vm_ws_url":"wss://paired.example.invalid","vm_auth_token":"a"}
            ]}),
            "/device_token/refresh" => {
                assert!(self.hold);
                assert_eq!(token, "hatch_refresh:renew");
                assert_eq!(body.unwrap(), json!({"device_id":"dev","sdk_token":"sdk"}));
                if self.fail_refresh {
                    return Err(Error::Timeout);
                }
                json!({"payload":{"access_token":"new","refresh_token":"updated"}})
            }
            "/vm/wake" => {
                assert_eq!(token, "new");
                assert_eq!(body.unwrap(), json!({"vm_id":"paired"}));
                Value::Null
            }
            _ => unreachable!(),
        };
        Ok((200, data.to_string().into_bytes()))
    }

    async fn post(&mut self, vm: &Vm, body: &[u8]) -> Result<(), Error> {
        assert!(!self.hold);
        assert_eq!(vm.id, "paired");
        assert_eq!(vm.auth, "a");
        assert_eq!(body, b"test");
        self.calls.push("chat".into());
        self.outcomes.pop_front().unwrap()
    }

    async fn save(&mut self, _: &Credentials, c: &Credentials) -> Result<(), Error> {
        self.hold = c.refresh_hold_until != 0;
        Ok(())
    }
}

#[tokio::test]
async fn refresh_and_wake_once_only_before_delivery() {
    let mut api = Fake::default();
    api.outcomes.extend([Err(Error::Sleeping), Ok(())]);
    let mut c = credentials();
    notify(&mut api, &mut c, b"test", Duration::ZERO)
        .await
        .unwrap();
    assert_eq!(c.refresh_token, "updated");
    assert_eq!(
        api.calls,
        [
            "/fetch_vms",
            "/device_token/refresh",
            "/fetch_vms",
            "chat",
            "/vm/wake",
            "/fetch_vms",
            "chat"
        ]
    );
    api.calls.clear();
    api.outcomes.push_back(Err(Error::Uncertain));
    assert_eq!(
        notify(&mut api, &mut c, b"test", Duration::ZERO).await,
        Err(Error::Uncertain)
    );
    assert_eq!(api.calls, ["/fetch_vms", "chat"]);
}

#[tokio::test]
async fn refresh_timeout_does_not_replay_token() {
    let mut api = Fake {
        fail_refresh: true,
        ..Default::default()
    };
    let mut c = credentials();
    assert_eq!(
        notify(&mut api, &mut c, b"test", Duration::ZERO).await,
        Err(Error::Timeout)
    );
    assert_eq!(
        notify(&mut api, &mut c, b"test", Duration::ZERO).await,
        Err(Error::Credentials)
    );
    assert!(api.hold);
    assert_eq!(
        api.calls,
        ["/fetch_vms", "/device_token/refresh", "/fetch_vms"]
    );
}

#[tokio::test]
async fn require_known_hosts_and_pinned_vm() {
    let mut api = Fake::default();
    let mut c = credentials();
    c.noise_host = "example.invalid".into();
    assert!(matches!(vm(&mut api, &c).await, Err(Error::Credentials)));
    c.noise_host.clear();
    c.api_url = "https://api.muse.ai@example.invalid".into();
    assert!(matches!(vm(&mut api, &c).await, Err(Error::Credentials)));
    c.api_url.clear();
    c.access_token = "bad\nvalue".into();
    assert!(matches!(vm(&mut api, &c).await, Err(Error::Credentials)));
    assert!(api.calls.is_empty());
    c.access_token = "new".into();
    c.preferred_vm_id = Some("missing".into());
    assert!(matches!(vm(&mut api, &c).await, Err(Error::Server)));
    c.preferred_vm_id = None;
    assert_eq!(vm(&mut api, &c).await.unwrap().id, "other");
}
