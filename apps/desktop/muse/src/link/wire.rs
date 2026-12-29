//! Muse gadget daemon framing, stream 1. See Meta's muse-gadget-sdk
//! (Apache-2.0), noise/{envelope,framing}.py, and macOS MuseLink.swift.
use crate::Error::{self, Uncertain};
use base64::{engine::general_purpose::STANDARD, Engine};
use serde_json::{json, Value};
use uuid::Uuid;

pub(super) fn chat(
    device: &str,
    session: &str,
    text: &str,
    image: Option<&[u8]>,
) -> Result<Vec<u8>, Error> {
    if device.is_empty() || session.trim().is_empty() {
        return Err(Error::Credentials);
    }
    let has_text = !text.trim().is_empty();
    if !has_text && image.is_none() {
        return Err(Error::Rejected);
    }
    let mut body = json!({
        "device_id": device, "session_id": session,
        "message": text, "output_modality": "text"
    });
    if let Some(png) = image {
        if png.is_empty() || png.len() > 2 * 1024 * 1024 {
            return Err(Error::Rejected);
        }
        // When items are present the service reads only those. Include the caption there.
        let mut items = Vec::new();
        if has_text {
            items.push(json!({"type":"text","text":text}));
        }
        items.push(json!({
            "type":"image", "mime_type":"image/png", "filename":"NBeeTV.png",
            "data_base64":STANDARD.encode(png)
        }));
        body["items"] = Value::Array(items);
    }
    let raw = serde_json::to_vec(&body).map_err(|_| Error::Rejected)?;
    if raw.len() > 4 * 1024 * 1024 {
        return Err(Error::Rejected);
    }
    Ok(raw)
}

fn varint(out: &mut Vec<u8>, mut n: u64) {
    while n >= 128 {
        out.push((n as u8) | 128);
        n >>= 7;
    }
    out.push(n as u8);
}

fn bytes(out: &mut Vec<u8>, field: u8, data: &[u8]) {
    out.push(field << 3 | 2);
    varint(out, data.len() as u64);
    out.extend_from_slice(data);
}

fn frame(kind: u8, data: &[u8]) -> Vec<u8> {
    let mut stream = vec![8, 1]; // stream_id
    bytes(&mut stream, kind, data);
    let mut daemon = Vec::new();
    bytes(&mut daemon, 2, &stream);
    let mut frame = vec![8];
    varint(&mut frame, Uuid::new_v4().as_u64_pair().0);
    frame.extend([24, 1]); // single Noise frame
    bytes(&mut frame, 4, &daemon);
    frame
}

// Avoid holding a second complete copy of a large attachment during transmission.
pub(super) fn upload(body: &[u8]) -> impl Iterator<Item = Vec<u8>> + '_ {
    let mut req = Vec::new();
    bytes(&mut req, 1, b"POST");
    bytes(&mut req, 2, b"/chat/stream");
    for (name, value) in [
        ("Content-Type", "application/json"),
        ("x-request-id", &Uuid::new_v4().to_string()),
        ("x-app-id", "musegadget"),
    ] {
        let mut header = Vec::new();
        bytes(&mut header, 1, name.as_bytes());
        bytes(&mut header, 2, value.as_bytes());
        bytes(&mut req, 3, &header);
    }
    let mut rest = body;
    if body.len() <= 60 * 1024 {
        bytes(&mut req, 4, body);
        req.extend([40, 1]); // end_body
        rest = &[];
    }
    let chunks = rest.chunks(16 * 1024);
    let count = chunks.len();
    std::iter::once(frame(2, &req)).chain(chunks.enumerate().map(move |(index, data)| {
        let mut part = Vec::new();
        bytes(&mut part, 1, data);
        if index + 1 == count {
            part.extend([16, 1]);
        }
        frame(4, &part)
    }))
}

fn read(input: &mut &[u8]) -> Result<u64, Error> {
    let mut value = 0;
    for shift in (0..=63).step_by(7) {
        let (&byte, tail) = input.split_first().ok_or(Uncertain)?;
        *input = tail;
        if shift == 63 && byte > 1 {
            return Err(Uncertain);
        }
        value |= u64::from(byte & 127) << shift;
        if byte < 128 {
            return Ok(value);
        }
    }
    Err(Uncertain)
}

#[derive(Default)]
struct Fields<'a> {
    number: [Option<u64>; 6],
    data: [Option<&'a [u8]>; 6],
}

// Only the listed fields are singular. Skip other fields, including repeated headers,
// without allocation. Reject ambiguous statuses, stream IDs and end flags.
fn parse<'a>(mut input: &'a [u8], numbers: &[usize], blobs: &[usize]) -> Result<Fields<'a>, Error> {
    let mut out = Fields::default();
    while !input.is_empty() {
        let tag = read(&mut input)?;
        let field = usize::try_from(tag >> 3).map_err(|_| Uncertain)?;
        let wire = tag & 7;
        if !(1..=0x1fffffff).contains(&field)
            || (19000..=19999).contains(&field)
            || (numbers.contains(&field) && wire != 0)
            || (blobs.contains(&field) && wire != 2)
        {
            return Err(Uncertain);
        }
        match wire {
            0 => {
                let value = read(&mut input)?;
                if numbers.contains(&field) && out.number[field].replace(value).is_some() {
                    return Err(Uncertain);
                }
            }
            1 | 2 | 5 => {
                let size = match wire {
                    1 => 8,
                    5 => 4,
                    _ => read(&mut input)?,
                };
                if size > input.len() as u64 {
                    return Err(Uncertain);
                }
                let (value, tail) = input.split_at(size as usize);
                if blobs.contains(&field) && out.data[field].replace(value).is_some() {
                    return Err(Uncertain);
                }
                input = tail;
            }
            _ => return Err(Uncertain),
        }
    }
    Ok(out)
}

#[derive(Default)]
pub(super) struct Reply {
    fragments: Vec<Option<Vec<u8>>>,
    chunk_id: u64,
    received: usize,
    has_status: bool,
    body: Vec<u8>,
}

impl Reply {
    pub(super) fn accept(&mut self, frame: &[u8]) -> Result<bool, Error> {
        let noise = parse(frame, &[1, 2, 3], &[4])?;
        let id = noise.number[1].unwrap_or_default();
        let index = noise.number[2].unwrap_or_default();
        let count = noise.number[3].unwrap_or(1);
        let part = noise.data[4].ok_or(Uncertain)?;
        if !(1..=256).contains(&count) || index >= count || part.len() > 65_489 {
            return Err(Uncertain);
        }
        self.received += part.len();
        if self.received > 2 * 1024 * 1024 {
            return Err(Uncertain);
        }
        if self.fragments.is_empty() {
            self.chunk_id = id;
            self.fragments.resize(count as usize, None);
        }
        if self.chunk_id != id
            || self.fragments.len() != count as usize
            || self.fragments[index as usize]
                .replace(part.to_vec())
                .is_some()
        {
            return Err(Uncertain);
        }
        if self.fragments.iter().any(Option::is_none) {
            return Ok(false);
        }
        let mut envelope = Vec::new();
        for piece in self.fragments.drain(..).flatten() {
            envelope.extend(piece);
        }

        let response = parse(&envelope, &[], &[1])?;
        let stream = parse(response.data[1].ok_or(Uncertain)?, &[1], &[2, 3, 4, 5])?;
        if stream.number[1] != Some(1) || stream.data.iter().flatten().count() != 1 {
            return Err(Uncertain);
        }
        let ended = if !self.has_status {
            let header = parse(stream.data[3].ok_or(Uncertain)?, &[1, 4], &[3])?;
            match header.number[1] {
                Some(200..=299) => self.has_status = true,
                Some(100..=599) => return Err(Error::Rejected),
                _ => return Err(Uncertain),
            }
            self.body
                .extend_from_slice(header.data[3].unwrap_or_default());
            header.number[4]
        } else {
            let chunk = parse(stream.data[4].ok_or(Uncertain)?, &[2], &[1])?;
            self.body
                .extend_from_slice(chunk.data[1].unwrap_or_default());
            chunk.number[2]
        };
        if self.body.len() > 1024 * 1024 {
            return Err(Uncertain);
        }
        match ended {
            None | Some(0) => return Ok(false),
            Some(1) => {}
            _ => return Err(Uncertain),
        }
        let ack: Value = serde_json::from_slice(&self.body).map_err(|_| Uncertain)?;
        let result = ack.get("result").unwrap_or(&ack);
        if ack["ok"] == false
            || result["message_id"]
                .as_str()
                .is_none_or(|id| id.trim().is_empty())
        {
            return Err(Uncertain);
        }
        Ok(true)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn chat_and_chunking() {
        let data = chat("dev", "side", "測試", Some(&[1, 2, 3])).unwrap();
        let body: Value = serde_json::from_slice(&data).unwrap();
        assert_eq!(body["items"][0]["text"], "測試");
        assert_eq!(body["items"][1]["data_base64"], "AQID");
        assert_eq!(body["session_id"], "side");
        assert_eq!(upload(&data).count(), 1);
        let mut image = vec![0xff; 2 * 1024 * 1024];
        let raw = chat("dev", "side", "", Some(&image)).unwrap();
        let frames: Vec<_> = upload(&raw).collect();
        assert!(frames.iter().all(|frame| frame.len() < 65_489));
        assert_eq!(frames.len(), 1 + raw.len().div_ceil(16 * 1024));
        let mut received = Vec::new();
        for (i, packet) in frames.iter().enumerate() {
            let outer = parse(packet, &[1, 3], &[4]).unwrap();
            let service = parse(outer.data[4].unwrap(), &[], &[2]).unwrap();
            let stream = parse(service.data[2].unwrap(), &[1], &[2, 4]).unwrap();
            assert_eq!(stream.number[1], Some(1));
            if i == 0 {
                let request = parse(stream.data[2].unwrap(), &[5], &[1, 2, 4]).unwrap();
                assert_eq!(request.data[2].unwrap(), b"/chat/stream");
                assert!(request.data[4].is_none());
            } else {
                let chunk = parse(stream.data[4].unwrap(), &[2], &[1]).unwrap();
                received.extend_from_slice(chunk.data[1].unwrap());
                assert_eq!(chunk.number[2] == Some(1), i + 1 == frames.len());
            }
        }
        assert_eq!(received, raw);
        image.push(0);
        assert_eq!(chat("dev", "side", "", Some(&image)), Err(Error::Rejected));
    }

    #[test]
    fn sdk_receipts() {
        // Same SDK fixtures as MuseLink.selfTest.
        let header = STANDARD
            .decode("CCoYASIWChQIARoQCMgBGgt7InJlc3VsdCI6ew==")
            .unwrap();
        let chunk = STANDARD
            .decode("CCoYASIdChsIASIXChMibWVzc2FnZV9pZCI6Im9rIn19EAE=")
            .unwrap();
        let empty = STANDARD.decode("CCoYASIPCg0IARoJCMgBGgJ7fSAB").unwrap();
        let denial = STANDARD.decode("CCoYASILCgkIARoFCJkDIAE=").unwrap();
        let mut ack = Reply::default();
        assert_eq!(ack.accept(&header), Ok(false));
        assert_eq!(ack.accept(&chunk), Ok(true));
        assert_eq!(Reply::default().accept(&chunk), Err(Uncertain));
        assert_eq!(Reply::default().accept(&empty), Err(Uncertain));
        assert_eq!(Reply::default().accept(&denial), Err(Error::Rejected));
        assert_eq!(Reply::default().accept(&[0xff; 12]), Err(Uncertain));
        let mut partial = Reply::default();
        let mut last = vec![8, 42, 16, 1, 24, 2];
        let mut first = vec![8, 42, 24, 2];
        bytes(&mut last, 4, &header[16..]);
        bytes(&mut first, 4, &header[6..16]);
        assert_eq!(partial.accept(&last), Ok(false));
        assert_eq!(partial.accept(&first), Ok(false));
        assert_eq!(partial.accept(&chunk), Ok(true));
        let mut repeated = Reply::default();
        assert_eq!(repeated.accept(&first), Ok(false));
        assert_eq!(repeated.accept(&first), Err(Uncertain));
    }
}
