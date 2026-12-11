//! One request and one answer per connection (Connection: close), parsed by httparse. Nothing a client announces is
//! ever allocated or waited for beyond the limits here. (tiny_http allocates an unread body's announced length when a
//! request is dropped: one request without the code, "Content-Length: 999999999999999", ended the process.)

use std::fs::File;
use std::io::{self, Read, Write};
use std::net::{Shutdown, TcpStream};
use std::time::{Duration, Instant};

const HEAD_MAX: usize = 16 << 10;
const HEAD_TIME: Duration = Duration::from_secs(10);
const IDLE: Duration = Duration::from_secs(30);
const LINGER: Duration = Duration::from_secs(3);

pub struct Request {
    pub method: String,
    pub url: String,
    headers: Vec<(String, String)>,
    /// The body's length; None when the client does not say.
    pub length: Option<u64>,
    early: io::Cursor<Vec<u8>>, // what came of the body together with the head
    stream: TcpStream,
    asks_first: bool, // Expect: 100-continue, not answered yet
}

pub enum Body {
    Bytes(Vec<u8>),
    File(io::Take<File>),
}

pub struct Reply {
    status: u16,
    headers: Vec<(&'static str, String)>,
    body: Body,
    length: u64,
}

fn bad(why: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, why)
}

impl Request {
    pub fn read(mut stream: TcpStream) -> io::Result<Self> {
        let (start, mut head) = (Instant::now(), Vec::with_capacity(2048));
        stream.set_write_timeout(Some(IDLE))?;
        loop {
            let left = HEAD_TIME.checked_sub(start.elapsed()).filter(|d| !d.is_zero()).ok_or_else(|| bad("too slow"))?;
            stream.set_read_timeout(Some(left))?;
            let mut piece = [0u8; 2048];
            let n = stream.read(&mut piece)?;
            if n == 0 {
                return Err(bad("cut off"));
            }
            head.extend_from_slice(&piece[..n]);
            let mut room = [httparse::EMPTY_HEADER; 64];
            let mut parsed = httparse::Request::new(&mut room);
            let end = match parsed.parse(&head).map_err(|_| bad("not HTTP"))? {
                httparse::Status::Complete(end) => end,
                httparse::Status::Partial if head.len() < HEAD_MAX => continue,
                httparse::Status::Partial => return Err(bad("head too long")),
            };
            let headers: Vec<(String, String)> = parsed
                .headers
                .iter()
                .map(|h| (h.name.to_ascii_lowercase(), String::from_utf8_lossy(h.value).trim().to_string()))
                .collect();
            let (method, url) = (parsed.method.unwrap_or_default().to_string(), parsed.path.unwrap_or_default().to_string());
            let one = |name: &str| {
                let mut all = headers.iter().filter(|(n, _)| n == name).map(|(_, v)| v);
                let first = all.next();
                if all.next().is_some() { Err(bad("a header twice")) } else { Ok(first) }
            };
            let (length, chunked, expect) = (one("content-length")?, one("transfer-encoding")?, one("expect")?);
            one("host")?;
            let length = match length {
                _ if chunked.is_some() => None,
                Some(l) if !l.is_empty() && l.bytes().all(|b| b.is_ascii_digit()) => {
                    Some(l.parse().map_err(|_| bad("length"))?)
                }
                Some(_) => return Err(bad("length")),
                None => None,
            };
            let asks_first = expect.is_some_and(|e| e.eq_ignore_ascii_case("100-continue"));
            stream.set_read_timeout(Some(IDLE))?;
            let early = io::Cursor::new(head.split_off(end));
            return Ok(Self { method, url, headers, length, early, stream, asks_first });
        }
    }

    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers.iter().find(|(n, _)| n == name).map(|(_, v)| v.as_str())
    }

    /// Reads the body, at most `limit` bytes of it.
    pub fn body(&mut self, limit: u64) -> io::Result<impl Read + '_> {
        if std::mem::take(&mut self.asks_first) {
            self.stream.write_all(b"HTTP/1.1 100 Continue\r\n\r\n")?;
        }
        let n = self.length.unwrap_or(0).min(limit);
        Ok((&mut self.early).chain(&mut self.stream).take(n))
    }

    pub fn answer(mut self, mut r: Reply) -> io::Result<()> {
        let mut head = format!("HTTP/1.1 {} {}\r\n", r.status, reason(r.status));
        for (name, value) in &r.headers {
            debug_assert!(!value.contains(['\r', '\n']));
            head += &format!("{name}: {value}\r\n");
        }
        head += &format!("Content-Length: {}\r\nConnection: close\r\n\r\n", r.length);
        self.stream.write_all(head.as_bytes())?;
        if self.method != "HEAD" {
            match &mut r.body {
                Body::Bytes(b) => self.stream.write_all(b)?,
                Body::File(f) => drop(io::copy(f, &mut self.stream)?),
            }
        }
        // closing while the client still sends makes it lose the answer: take what comes for a moment
        self.stream.shutdown(Shutdown::Write)?;
        self.stream.set_read_timeout(Some(Duration::from_millis(500)))?;
        let (start, mut sink) = (Instant::now(), [0u8; 16 << 10]);
        while start.elapsed() < LINGER && self.stream.read(&mut sink).is_ok_and(|n| n > 0) {}
        Ok(())
    }
}

impl Reply {
    pub fn new(status: u16, kind: &str, body: Body, length: u64) -> Self {
        let csp = "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; img-src 'self'; \
                   media-src 'self'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
        let headers = vec![
            ("Content-Type", kind.to_string()),
            ("Cache-Control", "no-store".into()),
            ("X-Content-Type-Options", "nosniff".into()),
            ("Referrer-Policy", "same-origin".into()), // no-referrer makes a browser post the code with "Origin: null"
            ("Content-Security-Policy", csp.into()),
        ];
        Self { status, headers, body, length }
    }

    pub fn bytes(status: u16, kind: &str, body: impl Into<Vec<u8>>) -> Self {
        let body: Vec<u8> = body.into();
        let n = body.len() as u64;
        Self::new(status, kind, Body::Bytes(body), n)
    }

    /// Adds a header. The value is ours: ASCII, names percent-encoded.
    pub fn with(mut self, name: &'static str, value: impl Into<String>) -> Self {
        self.headers.push((name, value.into()));
        self
    }
}

fn reason(status: u16) -> &'static str {
    match status {
        200 => "OK",
        201 => "Created",
        206 => "Partial Content",
        303 => "See Other",
        400 => "Bad Request",
        401 => "Unauthorized",
        403 => "Forbidden",
        404 => "Not Found",
        405 => "Method Not Allowed",
        411 => "Length Required",
        416 => "Range Not Satisfiable",
        421 => "Misdirected Request",
        429 => "Too Many Requests",
        507 => "Insufficient Storage",
        _ => "Error",
    }
}
