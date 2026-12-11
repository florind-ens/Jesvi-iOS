//! redwood-share: exchange files with the phone from any browser on the same Wi-Fi (an Apple Vision Pro's Safari, a
//! computer), for a phone that has no AirDrop. It shows one folder, Files > On My iPhone > Shared, and nothing else.
//!
//! What it allows, on purpose:
//!  - it listens on the Wi-Fi interface's address only, and answers only addresses of that network;
//!  - a six-digit code opens it (in the folder's "How to connect.txt", which the page never shows); ten wrong codes
//!    close the door for five minutes, for everybody;
//!  - files are added and read, never changed, replaced or deleted; no subfolders, no links, no hidden files;
//!  - it gives up root before it opens anything.
//!
//! Plain HTTP: a phone on a home network has no certificate that other devices trust. Not for public Wi-Fi.

mod http;
mod names;

use http::{Body, Reply, Request};
use names::{decode, encode, escape, free_name, parse_range, query_value, safe_name, size_text, with_links};
use std::ffi::{CStr, CString};
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, TcpListener, TcpStream};
use std::os::fd::AsRawFd;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const NOTE: &str = "How to connect.txt";
const GROUPS: &str = "/var/mobile/Containers/Shared/AppGroup";
const LOCAL_STORAGE: &[u8] = b"group.com.apple.FileProvider.LocalStorage";
const CODE_FILE: &str = "/var/mobile/Library/Redwood/share-code";
const MOBILE: u32 = 501;
const WRONG_LIMIT: u32 = 10;
const WRONG_PAUSE: Duration = Duration::from_secs(300);
const SESSIONS: usize = 16;
const KEEP_FREE: u64 = 1 << 30; // an upload never fills the phone's last GiB
const BUSY_LIMIT: usize = 24;
const TEXT_MAX: u64 = 64 << 10; // a text file up to this size is shown on the page,
const TEXTS: usize = 50; // the newest ones
const LOOK_AGAIN: Duration = Duration::from_secs(10);

struct Door {
    sessions: Vec<String>,
    wrong: u32,
    closed_until: Option<Instant>,
}

struct Share {
    dir: PathBuf,
    code: String,
    door: Mutex<Door>,
    busy: AtomicUsize,
}

fn other(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::Other, message.into())
}

fn random(bytes: &mut [u8]) -> io::Result<()> {
    File::open("/dev/urandom")?.read_exact(bytes)
}

fn random_hex() -> io::Result<String> {
    let mut b = [0u8; 16];
    random(&mut b)?;
    Ok(b.iter().map(|x| format!("{x:02x}")).collect())
}

fn same(a: &str, b: &str) -> bool {
    a.len() == b.len() && a.bytes().zip(b.bytes()).fold(0, |d, (x, y)| d | (x ^ y)) == 0
}

/// The interface's IPv4 address and netmask.
fn address_of(interface: &str) -> Option<(Ipv4Addr, Ipv4Addr)> {
    let ip = |p: *mut libc::sockaddr| {
        let s = unsafe { std::ptr::read_unaligned(p.cast::<libc::sockaddr_in>()) };
        Ipv4Addr::from(u32::from_be(s.sin_addr.s_addr))
    };
    let mut list = std::ptr::null_mut();
    if unsafe { libc::getifaddrs(&mut list) } != 0 {
        return None;
    }
    let (mut at, mut found) = (list, None);
    while !at.is_null() {
        let i = unsafe { &*at };
        let name = unsafe { CStr::from_ptr(i.ifa_name) }.to_bytes();
        if name == interface.as_bytes()
            && !i.ifa_addr.is_null()
            && !i.ifa_netmask.is_null()
            && i32::from(unsafe { (*i.ifa_addr).sa_family }) == libc::AF_INET
        {
            found = Some((ip(i.ifa_addr), ip(i.ifa_netmask)));
            break;
        }
        at = i.ifa_next;
    }
    unsafe { libc::freeifaddrs(list) };
    found
}

fn neighbour(peer: SocketAddr, own: Ipv4Addr, mask: Ipv4Addr) -> bool {
    match peer.ip() {
        IpAddr::V4(p) => u32::from(p) & u32::from(mask) == u32::from(own) & u32::from(mask),
        IpAddr::V6(_) => false,
    }
}

/// Files' own "On My iPhone" storage: the app group whose metadata names the local storage provider.
fn local_storage() -> Option<PathBuf> {
    fs::read_dir(GROUPS).ok()?.flatten().find_map(|g| {
        let meta = fs::read(g.path().join(".com.apple.mobile_container_manager.metadata.plist")).ok()?;
        let ours = meta.windows(LOCAL_STORAGE.len()).any(|w| w == LOCAL_STORAGE);
        let storage = g.path().join("File Provider Storage");
        (ours && storage.is_dir()).then_some(storage)
    })
}

fn drop_root() -> io::Result<()> {
    if unsafe { libc::geteuid() } != 0 {
        return Ok(());
    }
    let groups: [libc::gid_t; 1] = [MOBILE];
    let gone = unsafe {
        libc::setgroups(1, groups.as_ptr()) == 0 && libc::setgid(MOBILE) == 0 && libc::setuid(MOBILE) == 0
    };
    if gone && unsafe { libc::setuid(0) } != 0 {
        Ok(())
    } else {
        Err(other("could not give up root"))
    }
}

/// The code stays the same from start to start, in a file outside the shared folder.
fn load_code(path: &Path) -> io::Result<String> {
    match fs::read_to_string(path) {
        Ok(c) if c.trim().len() == 6 && c.trim().bytes().all(|b| b.is_ascii_digit()) => return Ok(c.trim().to_string()),
        Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e), // there, but not readable yet: launchd tries again
        _ => {}
    }
    let code = loop {
        let mut b = [0u8; 4];
        random(&mut b)?;
        let n = u32::from_le_bytes(b) & 0xf_ffff; // 20 bits, drawn again when too large: every code as likely
        if n < 1_000_000 {
            break format!("{n:06}");
        }
    };
    if let Some(d) = path.parent() {
        fs::create_dir_all(d)?;
    }
    let _ = fs::remove_file(path);
    OpenOptions::new().write(true).create_new(true).mode(0o600).open(path)?.write_all(code.as_bytes())?;
    Ok(code)
}

fn write_note(share: &Share, url: &str) {
    let text = format!(
        "Exchange files with this phone\n\n\
         1. Connect the other device to the same Wi-Fi as this phone.\n\
         2. Open this address in its browser:  {url}\n\
         3. Enter this code:  {}\n\n\
         Files you put in this folder show up on the page, and files sent from the page arrive here.\n\
         Texts and links: open the same address in Safari on this phone too, to send them or to copy them.\n\
         Transfers are not encrypted: use this on your own Wi-Fi, not on a public one.\n",
        share.code
    );
    let path = share.dir.join(NOTE);
    let is_file = fs::symlink_metadata(&path).is_ok_and(|m| m.is_file());
    if is_file && fs::read_to_string(&path).is_ok_and(|old| old == text) {
        return;
    }
    let _ = fs::remove_file(&path);
    let made = OpenOptions::new().write(true).create_new(true).mode(0o600).open(&path);
    if let Err(e) = made.and_then(|mut f| f.write_all(text.as_bytes())) {
        println!("share: {NOTE}: {e}");
    }
}

fn text(status: u16, message: &str) -> Reply {
    Reply::bytes(status, "text/plain; charset=utf-8", message)
}

fn page(status: u16, body: &str) -> Reply {
    Reply::bytes(
        status,
        "text/html; charset=utf-8",
        format!(
            "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content=\"width=device-width\">\
             <title>Shared with the phone</title><link rel=stylesheet href=/style.css>{body}</html>"
        ),
    )
}

fn login_page(status: u16, message: &str) -> Reply {
    let warning =
        if message.is_empty() { String::new() } else { format!("<p class=bad role=alert>{}</p>", escape(message)) };
    page(
        status,
        &format!(
            "<h1>Connect to the phone</h1><p>The code is on the phone: Files &gt; On My iPhone &gt; Shared &gt; \
             How to connect.</p>{warning}<form method=post action=/login><input class=code name=code aria-label=Code \
             inputmode=numeric autocomplete=off maxlength=6 required autofocus><button>Connect</button></form>"
        ),
    )
}

/// Types a browser may show in the page's own window. Nothing that can carry script: no SVG, no HTML.
fn viewable(name: &str) -> Option<&'static str> {
    match name.rsplit_once('.')?.1.to_ascii_lowercase().as_str() {
        "jpg" | "jpeg" => Some("image/jpeg"),
        "png" => Some("image/png"),
        "gif" => Some("image/gif"),
        "heic" => Some("image/heic"),
        "mp4" | "m4v" => Some("video/mp4"),
        "mov" => Some("video/quicktime"),
        "mp3" => Some("audio/mpeg"),
        "m4a" => Some("audio/mp4"),
        _ => None,
    }
}

/// rename(2) that fails when the new name is taken, instead of replacing it.
fn rename_new(from: &Path, to: &Path) -> io::Result<()> {
    let c = |p: &Path| CString::new(p.as_os_str().as_bytes()).map_err(|_| other("a NUL in a name"));
    let (a, b) = (c(from)?, c(to)?);
    if unsafe { libc::renamex_np(a.as_ptr(), b.as_ptr(), libc::RENAME_EXCL) } == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

impl Share {
    fn allowed(&self, rq: &Request) -> bool {
        let Some(cookies) = rq.header("cookie") else { return false };
        let Some(mine) = cookies.split(';').find_map(|c| c.trim().strip_prefix("share=")) else { return false };
        self.door.lock().is_ok_and(|d| d.sessions.iter().any(|s| same(s, mine)))
    }

    fn login(&self, rq: &mut Request) -> Reply {
        let mut body = String::new();
        if rq.body(64).and_then(|mut b| b.read_to_string(&mut body)).is_err() {
            return text(400, "Not understood.");
        }
        let given = query_value(&body, "code").unwrap_or_default();
        let Ok(mut d) = self.door.lock() else { return text(500, "Internal error.") };
        if let Some(t) = d.closed_until {
            if Instant::now() < t {
                return login_page(429, "Too many wrong codes. Try again in five minutes.");
            }
            d.closed_until = None;
            d.wrong = 0;
        }
        if !same(given.trim(), &self.code) {
            d.wrong += 1;
            if d.wrong >= WRONG_LIMIT {
                d.closed_until = Some(Instant::now() + WRONG_PAUSE);
                println!("share: {WRONG_LIMIT} wrong codes: closed for five minutes");
            }
            return login_page(403, "That code is not right.");
        }
        let Ok(key) = random_hex() else { return text(500, "Internal error.") };
        d.wrong = 0;
        if d.sessions.len() >= SESSIONS {
            d.sessions.remove(0);
        }
        d.sessions.push(key.clone());
        text(303, "").with("Location", "/").with("Set-Cookie", format!("share={key}; Path=/; HttpOnly; SameSite=Strict"))
    }

    fn list(&self) -> Reply {
        let mut files: Vec<_> = fs::read_dir(&self.dir)
            .into_iter()
            .flatten()
            .flatten()
            .filter_map(|e| {
                let (name, m) = (e.file_name().into_string().ok()?, fs::symlink_metadata(e.path()).ok()?);
                (m.is_file() && !name.starts_with('.') && name != NOTE).then(|| (m.modified().ok(), name, m.len()))
            })
            .collect();
        files.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
        let (mut rows, mut texts) = (String::new(), 0);
        for (_, name, len) in &files {
            let (link, name_html) = (encode(name), escape(name));
            rows += &format!("<li><span class=n>{name_html}<span class=s>{}</span></span>", size_text(*len));
            if viewable(name).is_some() {
                rows += &format!("<a href=\"/view/{link}\" aria-label=\"Open {name_html}\">Open</a>");
            }
            rows += &format!("<a href=\"/get/{link}\" aria-label=\"Download {name_html}\">Download</a>");
            if let Some(t) = (texts < TEXTS).then(|| self.short_text(name, *len)).flatten() {
                texts += 1;
                rows += &format!(
                    "<div class=t><div class=x>{}</div><button class=copy aria-label=\"Copy {name_html}\">Copy</button></div>",
                    with_links(&t)
                );
            }
            rows += "</li>";
        }
        if rows.is_empty() {
            rows = "<li>No files yet.</li>".into();
        }
        page(
            200,
            &format!(
                "<h1>Shared with the phone</h1><p>Files &gt; On My iPhone &gt; Shared</p>\
                 <div class=drop id=drop><label><input type=file id=pick multiple>\
                 <span class=pick>Send files to the phone</span></label>\
                 <div id=state role=status></div></div>\
                 <form id=note><textarea id=words rows=3 maxlength=16000 aria-label=\"Text or link\" \
                 placeholder=\"Type or paste a text or a link\"></textarea>\
                 <button>Send text</button> <button type=button id=again class=quiet>Refresh</button></form><ul>{rows}</ul><script src=/app.js></script>"
            ),
        )
    }

    /// What a small text file says, to show it on the page.
    fn short_text(&self, name: &str, len: u64) -> Option<String> {
        if len > TEXT_MAX || !name.to_ascii_lowercase().ends_with(".txt") {
            return None;
        }
        let mut t = String::new();
        self.open(name)?.0.take(TEXT_MAX).read_to_string(&mut t).ok()?;
        (!t.trim().is_empty() && !t.contains('\0')).then_some(t)
    }

    /// A file of the folder itself, opened without following a link.
    fn open(&self, name: &str) -> Option<(File, u64)> {
        if name.is_empty() || name.starts_with('.') || name.contains(['/', '\0']) || name.eq_ignore_ascii_case(NOTE) {
            return None;
        }
        let f = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(self.dir.join(name))
            .ok()?;
        let m = f.metadata().ok()?;
        m.is_file().then_some((f, m.len()))
    }

    fn read(&self, name: &str, view: bool, rq: &Request) -> Reply {
        let Some((mut f, len)) = self.open(name) else { return text(404, "There is no such file.") };
        let kind = if view { viewable(name) } else { None };
        let (status, from, to) = match rq.header("range").map(|r| parse_range(r, len)) {
            None | Some(Ok(None)) => (200, 0, len),
            Some(Ok(Some((a, b)))) => (206, a, b),
            Some(Err(())) => {
                return text(416, "").with("Content-Range", format!("bytes */{len}"));
            }
        };
        if f.seek(SeekFrom::Start(from)).is_err() {
            return text(500, "The file could not be read.");
        }
        let (n, how) = (to - from, if kind.is_some() { "inline" } else { "attachment" });
        let r = Reply::new(status, kind.unwrap_or("application/octet-stream"), Body::File(f.take(n)), n)
            .with("Accept-Ranges", "bytes")
            .with("Content-Disposition", format!("{how}; filename*=UTF-8''{}", encode(name)));
        if status == 206 {
            r.with("Content-Range", format!("bytes {from}-{}/{len}", to - 1))
        } else {
            r
        }
    }

    /// Free space, in bytes.
    fn room(&self) -> u64 {
        let Ok(p) = CString::new(self.dir.as_os_str().as_bytes()) else { return 0 };
        let mut s: libc::statvfs = unsafe { std::mem::zeroed() };
        if unsafe { libc::statvfs(p.as_ptr(), &mut s) } != 0 {
            return 0;
        }
        u64::from(s.f_bavail).saturating_mul(s.f_frsize)
    }

    fn upload(&self, query: &str, rq: &mut Request) -> Reply {
        let name = safe_name(&query_value(query, "name").unwrap_or_default());
        let Some(len) = rq.length else { return text(411, "The size of the file is missing.") };
        if len.saturating_add(KEEP_FREE) > self.room() {
            return text(507, "There is not enough free space on the phone.");
        }
        let Ok(tag) = random_hex() else { return text(500, "Internal error.") };
        let part = self.dir.join(format!(".part-{tag}"));
        match self.store(&part, &name, len, rq) {
            Ok(kept) => {
                println!("share: received a file of {len} bytes");
                text(201, &kept)
            }
            Err(e) => {
                let _ = fs::remove_file(&part);
                println!("share: upload failed: {e}");
                text(500, "The file did not arrive whole; nothing was kept.")
            }
        }
    }

    fn store(&self, part: &Path, name: &str, len: u64, rq: &mut Request) -> io::Result<String> {
        let mut f = OpenOptions::new().write(true).create_new(true).mode(0o644).open(part)?;
        let got = io::copy(&mut rq.body(len)?, &mut f)?;
        if got != len {
            return Err(other(format!("{got} of {len} bytes")));
        }
        f.sync_all()?;
        drop(f);
        for i in 1..1000 {
            let kept = free_name(name, i);
            if kept.eq_ignore_ascii_case(NOTE) {
                continue;
            }
            match rename_new(part, &self.dir.join(&kept)) {
                Err(e) if e.kind() == io::ErrorKind::AlreadyExists => {}
                Err(e) => return Err(e),
                Ok(()) => return Ok(kept),
            }
        }
        Err(other("no free name"))
    }

    fn answer(&self, rq: &mut Request, own: SocketAddr) -> Reply {
        // a page elsewhere must not reach this one through a name that points here (DNS rebinding), nor post to it
        let host = rq.header("host").unwrap_or_default().to_string();
        if host != own.to_string() && !host.ends_with(&format!(".local:{}", own.port())) {
            return text(421, "Open the address shown on the phone.");
        }
        let foreign = rq.header("origin").is_some_and(|o| o != format!("http://{host}"));
        let url = rq.url.clone();
        let (path, query) = url.split_once('?').unwrap_or((&url, ""));
        let get = matches!(rq.method.as_str(), "GET" | "HEAD");
        if get && path == "/style.css" {
            return Reply::bytes(200, "text/css; charset=utf-8", include_str!("style.css"));
        }
        if get && path == "/app.js" {
            return Reply::bytes(200, "text/javascript; charset=utf-8", include_str!("app.js"));
        }
        if !get && foreign {
            return text(403, "Not from this page.");
        }
        if rq.method == "POST" && path == "/login" {
            return self.login(rq);
        }
        if !self.allowed(rq) {
            return if get { login_page(200, "") } else { text(401, "Reload the page and enter the code again.") };
        }
        if rq.method == "PUT" && path == "/upload" {
            return self.upload(query, rq);
        }
        if !get {
            return text(405, "Not possible here.");
        }
        if path == "/" {
            return self.list();
        }
        for (at, view) in [("/get/", false), ("/view/", true)] {
            if let Some(name) = path.strip_prefix(at).and_then(decode) {
                return self.read(&name, view, rq);
            }
        }
        text(404, "There is no such page.")
    }
}

fn connection(share: &Share, stream: TcpStream, own: SocketAddr) {
    let Ok(mut rq) = Request::read(stream) else { return };
    let r = share.answer(&mut rq, own);
    let _ = rq.answer(r);
}

/// Serves on this address until the interface has another one.
fn serve(share: &Arc<Share>, interface: &str, port: u16, ip: Ipv4Addr, mask: Ipv4Addr) -> io::Result<()> {
    let own = SocketAddr::from((ip, port));
    let door = TcpListener::bind(own)?;
    door.set_nonblocking(true)?;
    write_note(share, &format!("http://{own}"));
    println!("share: http://{own}");
    let mut checked = Instant::now();
    loop {
        let mut wait = libc::pollfd { fd: door.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        unsafe { libc::poll(&mut wait, 1, LOOK_AGAIN.as_millis() as libc::c_int) };
        match door.accept() {
            Ok((stream, peer)) if neighbour(peer, ip, mask) && stream.set_nonblocking(false).is_ok() => {
                if share.busy.fetch_add(1, Ordering::SeqCst) >= BUSY_LIMIT {
                    share.busy.fetch_sub(1, Ordering::SeqCst);
                } else {
                    let share = Arc::clone(share);
                    std::thread::spawn(move || {
                        connection(&share, stream, own);
                        share.busy.fetch_sub(1, Ordering::SeqCst);
                    });
                }
            }
            Ok(_) => {}
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => {}
            Err(e) => {
                println!("share: {e}");
                std::thread::sleep(Duration::from_secs(1));
            }
        }
        if checked.elapsed() >= LOOK_AGAIN {
            checked = Instant::now();
            if address_of(interface) != Some((ip, mask)) {
                println!("share: the Wi-Fi address changed");
                return Ok(());
            }
        }
    }
}

fn run() -> io::Result<()> {
    let (mut dir, mut interface, mut port, mut code) = (None, "en0".to_string(), 8088u16, PathBuf::from(CODE_FILE));
    let mut args = std::env::args().skip(1);
    while let Some(a) = args.next() {
        let v = args.next().ok_or_else(|| other(format!("{a}: value missing")))?;
        match a.as_str() {
            "--dir" => dir = Some(PathBuf::from(v)),
            "--interface" => interface = v,
            "--port" => port = v.parse().map_err(|_| other("--port: not a port"))?,
            "--code-file" => code = v.into(),
            _ => return Err(other(format!("{a}: unknown"))),
        }
    }
    drop_root()?;
    let dir = match dir {
        Some(d) => d,
        None => loop {
            if let Some(s) = local_storage() {
                break s.join("Shared");
            }
            std::thread::sleep(LOOK_AGAIN); // a fresh phone: Files makes its storage when it is first opened
        },
    };
    if fs::symlink_metadata(&dir).is_err() {
        fs::create_dir(&dir)?;
        fs::set_permissions(&dir, fs::Permissions::from_mode(0o755))?;
    }
    if !fs::symlink_metadata(&dir)?.is_dir() {
        return Err(other("the shared folder is not a folder"));
    }
    for e in fs::read_dir(&dir)?.flatten() {
        if e.file_name().to_string_lossy().starts_with(".part-") {
            let _ = fs::remove_file(e.path()); // an upload of ours that a restart cut off
        }
    }
    let code = load_code(&code)?;
    let door = Mutex::new(Door { sessions: vec![], wrong: 0, closed_until: None });
    let share = Arc::new(Share { dir, code, door, busy: AtomicUsize::new(0) });
    loop {
        if let Some((ip, mask)) = address_of(&interface) {
            if let Err(e) = serve(&share, &interface, port, ip, mask) {
                println!("share: {ip}:{port}: {e}");
            }
        }
        std::thread::sleep(Duration::from_secs(5));
    }
}

fn main() {
    if let Err(e) = run() {
        println!("share: {e}");
        std::process::exit(1);
    }
}
