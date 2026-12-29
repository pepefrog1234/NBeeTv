// Each pairing owns its own copy of the disclosure revision. Never fall back
// to plaintext if the user's vault is locked, missing or unreadable.
use crate::{Credentials, Error};
use serde::{Deserialize, Serialize};
use std::time::Duration;
use zeroize::Zeroizing;

const DISCLOSURE: u32 = 1;
#[derive(Serialize, Deserialize)]
pub struct Record {
    pub credentials: Credentials,
    revision: u32,
}
impl Record {
    pub fn accepted(&self) -> bool {
        self.revision == DISCLOSURE
    }
}

pub async fn load() -> Result<Option<Record>, Error> {
    let Some(raw) = time_limit(os::read()).await? else {
        return Ok(None);
    };
    let record: Record = serde_json::from_slice(&raw).map_err(|_| Error::Storage)?;
    if !record
        .credentials
        .device_id
        .strip_prefix("gadget-")
        .is_some_and(|s| s.len() == 6 && s.bytes().all(|c| c.is_ascii_hexdigit()))
        || uuid::Uuid::parse_str(&record.credentials.session_id).is_err()
    {
        return Err(Error::Storage);
    }
    Ok(Some(record))
}
async fn time_limit<T>(f: impl std::future::Future<Output = Result<T, Error>>) -> Result<T, Error> {
    tokio::time::timeout(Duration::from_secs(25), f)
        .await
        .map_err(|_| Error::Storage)?
}
// Two receivers may be running at once. Take a per-user file lock only
// around the vault transaction. No key material goes into this file and
// no HTTP request runs under the lock.
async fn mutation_lock() -> Result<std::fs::File, Error> {
    use std::{fs, path::PathBuf};
    let base = if cfg!(windows) {
        std::env::var_os("LOCALAPPDATA").map(PathBuf::from)
    } else {
        std::env::var_os("XDG_RUNTIME_DIR")
            .map(PathBuf::from)
            .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/share")))
    };
    let dir = base
        .filter(|p| p.is_absolute())
        .ok_or(Error::Storage)?
        .join("NBeeTV");
    fs::create_dir_all(&dir).map_err(|_| Error::Storage)?;
    let file = fs::File::options()
        .create(true)
        .truncate(false)
        .write(true)
        .read(true)
        .open(dir.join("muse-vault.lock"))
        .map_err(|_| Error::Storage)?;
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            match file.try_lock() {
                Ok(()) => return Ok(file),
                Err(fs::TryLockError::WouldBlock) => {
                    tokio::time::sleep(Duration::from_millis(25)).await
                }
                Err(fs::TryLockError::Error(_)) => return Err(Error::Storage),
            }
        }
    })
    .await
    .map_err(|_| Error::Storage)?
}

async fn store(c: &Credentials, prior: Option<&Credentials>) -> Result<(), Error> {
    let _lock = mutation_lock().await?;
    let new = prior.is_none();
    match (load().await?, prior) {
        (None, None) => (),
        (Some(old), Some(expected))
            if old.credentials == *expected && old.credentials.session_id == c.session_id => {}
        _ => return Err(Error::Cancelled),
    }
    let record = Record {
        credentials: c.clone(),
        revision: DISCLOSURE,
    };
    let raw = Zeroizing::new(serde_json::to_vec(&record).map_err(|_| Error::Storage)?);
    time_limit(os::write(&raw, new)).await
}
pub async fn add(c: &Credentials) -> Result<(), Error> {
    store(c, None).await
}
pub async fn update(prior: &Credentials, c: &Credentials) -> Result<(), Error> {
    store(c, Some(prior)).await
}
pub async fn remove(id: &str) -> Result<(), Error> {
    let _lock = mutation_lock().await?;
    if let Some(existing) = load().await? {
        if existing.credentials.session_id != id {
            return Err(Error::Cancelled);
        }
        time_limit(os::remove()).await?;
    }
    Ok(())
}

#[cfg(target_os = "linux")]
mod os {
    use super::*;
    use secret_service::{EncryptionType, SecretService};
    use std::collections::HashMap;

    enum Operation<'a> {
        Read,
        Save(&'a [u8], bool),
        Remove,
    }
    async fn access(op: Operation<'_>) -> Result<Option<Zeroizing<Vec<u8>>>, Error> {
        let err = |_| Error::Storage;
        let vault = SecretService::connect(EncryptionType::Dh)
            .await
            .map_err(err)?;
        let collection = vault.get_default_collection().await.map_err(err)?;
        if collection.is_locked().await.map_err(err)? {
            collection.unlock().await.map_err(err)?;
        }
        let attrs = HashMap::from([
            (
                "application",
                if cfg!(test) {
                    "tw.yakumo.nbeetv.offline-test"
                } else {
                    "tw.yakumo.nbeetv"
                },
            ),
            ("service", "muse-device-v1"),
        ]);
        let mut items = collection.search_items(attrs.clone()).await.map_err(err)?;
        if items.len() > 1 {
            return Err(Error::Storage);
        }
        match (op, items.pop()) {
            (Operation::Read, Some(item)) => {
                return Ok(Some(Zeroizing::new(item.get_secret().await.map_err(err)?)))
            }
            (Operation::Save(bytes, true), None) => {
                collection
                    .create_item("NBeeTV · Muse", attrs, bytes, false, "application/json")
                    .await
                    .map_err(err)?;
            }
            (Operation::Save(bytes, false), Some(item)) => item
                .set_secret(bytes, "application/json")
                .await
                .map_err(err)?,
            (Operation::Save(..), _) => return Err(Error::Cancelled),
            (Operation::Remove, Some(item)) => item.delete().await.map_err(err)?,
            (_, None) => (),
        }
        Ok(None)
    }
    pub async fn read() -> Result<Option<Zeroizing<Vec<u8>>>, Error> {
        access(Operation::Read).await
    }
    pub async fn write(bytes: &[u8], new: bool) -> Result<(), Error> {
        access(Operation::Save(bytes, new)).await.map(|_| ())
    }
    pub async fn remove() -> Result<(), Error> {
        access(Operation::Remove).await.map(|_| ())
    }
}

#[cfg(target_os = "windows")]
mod os {
    use super::*;
    use std::{
        fs,
        io::Write,
        path::PathBuf,
        ptr::{null, null_mut},
    };
    use windows_sys::Win32::{Foundation::LocalFree, Security::Cryptography::*};
    use zeroize::Zeroize;

    #[cfg(test)]
    fn path() -> Result<PathBuf, Error> {
        use std::sync::OnceLock;
        static TEST_PATH: OnceLock<PathBuf> = OnceLock::new();
        Ok(TEST_PATH
            .get_or_init(|| {
                std::env::temp_dir().join(format!("nbtv-muse-{}.dpapi", uuid::Uuid::new_v4()))
            })
            .clone())
    }

    #[cfg(not(test))]
    fn path() -> Result<PathBuf, Error> {
        let dir = PathBuf::from(std::env::var_os("LOCALAPPDATA").ok_or(Error::Storage)?);
        if !dir.is_absolute() {
            return Err(Error::Storage);
        }
        Ok(dir.join("NBeeTV").join("muse-device-v1.dpapi"))
    }
    fn dpapi(data: &[u8], encrypt: bool) -> Result<Zeroizing<Vec<u8>>, Error> {
        let input = CRYPT_INTEGER_BLOB {
            cbData: data.len().try_into().map_err(|_| Error::Storage)?,
            pbData: data.as_ptr().cast_mut(),
        };
        let mut output = CRYPT_INTEGER_BLOB::default();
        // SAFETY: DPAPI reads the supplied slice synchronously. Output belongs
        // to LocalAlloc and is cleared and freed before returning our copy.
        unsafe {
            let ok = if encrypt {
                CryptProtectData(
                    &input,
                    null(),
                    null(),
                    null(),
                    null(),
                    CRYPTPROTECT_UI_FORBIDDEN,
                    &mut output,
                )
            } else {
                CryptUnprotectData(
                    &input,
                    null_mut(),
                    null(),
                    null(),
                    null(),
                    CRYPTPROTECT_UI_FORBIDDEN,
                    &mut output,
                )
            };
            if ok == 0 || output.pbData.is_null() {
                return Err(Error::Storage);
            }
            let buf = std::slice::from_raw_parts_mut(output.pbData, output.cbData as usize);
            let result = Zeroizing::new(buf.to_vec());
            buf.zeroize();
            LocalFree(output.pbData.cast());
            Ok(result)
        }
    }
    pub async fn read() -> Result<Option<Zeroizing<Vec<u8>>>, Error> {
        match fs::read(path()?) {
            Ok(data) => dpapi(&data, false).map(Some),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
            Err(_) => Err(Error::Storage),
        }
    }
    pub async fn write(bytes: &[u8], new: bool) -> Result<(), Error> {
        let output = dpapi(bytes, true)?;
        let dest = path()?;
        let tmp = dest.with_extension(uuid::Uuid::new_v4().to_string());
        fs::create_dir_all(dest.parent().ok_or(Error::Storage)?).map_err(|_| Error::Storage)?;
        let result = (|| -> std::io::Result<()> {
            let mut f = fs::File::create_new(&tmp)?;
            f.write_all(&output)?;
            f.sync_all()?;
            drop(f);
            if new {
                fs::hard_link(&tmp, &dest)
            } else {
                fs::rename(&tmp, &dest)
            }
        })();
        let _ = fs::remove_file(tmp);
        result.map_err(|_| Error::Storage)
    }
    pub async fn remove() -> Result<(), Error> {
        fs::remove_file(path()?).map_err(|_| Error::Storage)
    }
}

// The development-only SDL build on other hosts has no device transport.
// The native macOS app continues to use its Swift Keychain implementation.
#[cfg(not(any(target_os = "windows", target_os = "linux")))]
mod os {
    use super::*;
    pub async fn read() -> Result<Option<Zeroizing<Vec<u8>>>, Error> {
        Ok(None)
    }
    pub async fn write(_: &[u8], _: bool) -> Result<(), Error> {
        Err(Error::Storage)
    }
    pub async fn remove() -> Result<(), Error> {
        Err(Error::Storage)
    }
}
