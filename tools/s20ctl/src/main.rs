//! s20ctl: one entry point for debugging Jesvi iOS on the Galaxy S20 (x1slte, SM-G980F).
//!
//! It reimplements nothing: each command calls what already does the job.
//! - boot-log: the loader's "Log access (USB)" mode over fastboot (`oem lastlog` / `oem log` + `get_staged`),
//!   as `./x1slte.sh ulog` and `tools/logs/get-logs.sh` do.
//! - log: rwlogd on the phone (port 8080: `/log`, `/tail?log=N&dmesg=N`), as `./x1slte.sh wlog` / `wtail` do.
//! - ctl: rwlogd's `/menu` (Log access, Download Mode) and, for a negroni-style USB command server, `op10tool ctl`
//!   (akshaynexus/iOSPlus10, MIT).
//! - panic: the panic block of the last run's log, symbolized by `oneios-tool sym kernel` (akshaynexus/OneiOS, MIT).
//! - phone / op10 / oneios: `oneios-tool phone`, `op10tool` and `oneios-tool` passed through as they are.

use anyhow::{bail, Context, Result};
use clap::{Parser, Subcommand};
use std::fs;
use std::io::{Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, Stdio};
use std::thread::sleep;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

/// The phone's address on the USB cable's network (usb_ecm=1); Wi-Fi addresses change, so give --host or Y2S_IP.
const DEFAULT_HOST: &str = "10.77.0.2";
const RWLOGD_PORT: u16 = 8080;

#[derive(Parser)]
#[command(name = "s20ctl", version, about = "Jesvi iOS (Galaxy S20) debug entry point", long_about = None)]
struct Cli {
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// The last run's kernel log from the loader's "Log access (USB)" mode (fastboot oem lastlog)
    BootLog {
        /// the loader's own log instead (fastboot oem log)
        #[arg(long)]
        loader: bool,
        /// where to write the text (default: logs/<what>-<time>.txt)
        #[arg(long)]
        out: Option<PathBuf>,
        /// seconds to wait for the phone in Log access
        #[arg(long, default_value_t = 60)]
        wait: u64,
    },
    /// The last kernel panic: cut from the last run's log (or --log) and symbolized with `oneios-tool sym kernel`
    Panic {
        /// a log already on disk instead of reading the phone
        #[arg(long)]
        log: Option<PathBuf>,
        /// directory for the raw log and the panic block
        #[arg(long, default_value = "logs")]
        out: PathBuf,
        /// print the panic block only, do not run oneios-tool
        #[arg(long)]
        no_sym: bool,
        /// extra arguments for `oneios-tool sym kernel` (e.g. -- --kernel PATH/xnu.macho --slide HEX)
        #[arg(last = true)]
        sym_args: Vec<String>,
    },
    /// The kernel console from rwlogd while iOS runs (USB network or Wi-Fi)
    Log {
        /// keep following new lines (Ctrl-C ends)
        #[arg(short, long)]
        follow: bool,
        /// the phone's address, HOST or HOST:PORT (default: $Y2S_IP, else 10.77.0.2; port 8080)
        #[arg(long)]
        host: Option<String>,
        /// also write what is printed to this file
        #[arg(long)]
        out: Option<PathBuf>,
    },
    /// Control the running phone
    Ctl {
        #[command(subcommand)]
        what: CtlCmd,
    },
    /// `oneios-tool phone ...` (adb staging, sparse writes, sums); arguments go through unchanged
    #[command(disable_help_flag = true)]
    Phone {
        #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
        args: Vec<String>,
    },
    /// `op10tool ...` (img2simg/simg2img, im4p, ipsw-get, uefi-unpack, uefi-portpatch, ctl, bootlog)
    #[command(disable_help_flag = true)]
    Op10 {
        #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
        args: Vec<String>,
    },
    /// `oneios-tool ...` (sym, sym kernel, log, ioslog, image, a64, ...)
    #[command(disable_help_flag = true)]
    Oneios {
        #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
        args: Vec<String>,
    },
    /// Which of the tools this wraps are installed, and whether the phone answers
    Doctor {
        #[arg(long)]
        host: Option<String>,
    },
}

#[derive(Subcommand)]
enum CtlCmd {
    /// Does rwlogd answer?
    Ping {
        #[arg(long)]
        host: Option<String>,
    },
    /// Leave iOS for the loader's Log access (USB) mode (rwlogd /menu?to=1)
    LogAccess {
        #[arg(long)]
        host: Option<String>,
    },
    /// Leave iOS for Samsung's Download Mode (rwlogd /menu?to=3)
    DownloadMode {
        #[arg(long)]
        host: Option<String>,
    },
    /// `op10tool ctl ...`: a negroni-style USB command server (UDP 5141), for a kernel that carries one
    #[command(disable_help_flag = true)]
    Usb {
        #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
        args: Vec<String>,
    },
}

fn main() -> ExitCode {
    match run(Cli::parse()) {
        Ok(code) => code,
        Err(e) => {
            eprintln!("s20ctl: {e:#}");
            ExitCode::FAILURE
        }
    }
}

fn run(cli: Cli) -> Result<ExitCode> {
    match cli.cmd {
        Cmd::BootLog { loader, out, wait } => {
            let what = if loader { "loader" } else { "lastlog" };
            let text = fastboot_log(loader, wait)?;
            let out = out.unwrap_or_else(|| PathBuf::from("logs").join(format!("{what}-{}.txt", stamp())));
            write_file(&out, text.as_bytes())?;
            print!("{text}");
            eprintln!("s20ctl: {} bytes -> {}", text.len(), out.display());
            Ok(ExitCode::SUCCESS)
        }
        Cmd::Panic { log, out, no_sym, sym_args } => panic_cmd(log, &out, no_sym, &sym_args),
        Cmd::Log { follow, host, out } => {
            let host = host_of(host);
            if follow { follow_log(&host, out.as_deref()) } else { whole_log(&host, out.as_deref()) }
        }
        Cmd::Ctl { what } => match what {
            CtlCmd::Ping { host } => {
                let host = host_of(host);
                http_get(&host, "/", 4).with_context(|| format!("rwlogd at {host} does not answer"))?;
                println!("rwlogd answers at {host}");
                Ok(ExitCode::SUCCESS)
            }
            CtlCmd::LogAccess { host } => menu(&host_of(host), 1, "Log access (USB)"),
            CtlCmd::DownloadMode { host } => menu(&host_of(host), 3, "Download Mode"),
            CtlCmd::Usb { args } => passthrough("op10tool", &prepend("ctl", args)),
        },
        Cmd::Phone { args } => passthrough("oneios-tool", &prepend("phone", args)),
        Cmd::Op10 { args } => passthrough("op10tool", &args),
        Cmd::Oneios { args } => passthrough("oneios-tool", &args),
        Cmd::Doctor { host } => doctor(&host_of(host)),
    }
}

/* ---------------------------------------------------------------- fastboot (Log access mode) */

fn fastboot() -> String {
    std::env::var("FASTBOOT").unwrap_or_else(|_| "fastboot".into())
}

fn fastboot_wait(secs: u64) -> Result<()> {
    let fb = fastboot();
    let end = Instant::now() + Duration::from_secs(secs);
    loop {
        let o = Command::new(&fb)
            .arg("devices")
            .output()
            .with_context(|| format!("cannot run `{fb}` (install platform-tools or set FASTBOOT)"))?;
        if String::from_utf8_lossy(&o.stdout).contains("fastboot") {
            return Ok(());
        }
        if Instant::now() >= end {
            bail!("no fastboot device: on the phone choose \"Log access (USB)\" in the menu (or `s20ctl ctl log-access`) and plug the cable in");
        }
        sleep(Duration::from_secs(1));
    }
}

/// `fastboot oem lastlog|log` then `fastboot get_staged`: the staged buffer, NUL bytes dropped.
fn fastboot_log(loader: bool, wait: u64) -> Result<String> {
    fastboot_wait(wait)?;
    let fb = fastboot();
    let oem = if loader { "log" } else { "lastlog" };
    let st = Command::new(&fb).args(["oem", oem]).stdout(Stdio::null()).stderr(Stdio::null()).status()?;
    if !st.success() {
        bail!("`{fb} oem {oem}` failed");
    }
    let tmp = std::env::temp_dir().join(format!("s20ctl-{}-{}.bin", std::process::id(), stamp()));
    let st = Command::new(&fb).arg("get_staged").arg(&tmp).stdout(Stdio::null()).stderr(Stdio::null()).status()?;
    if !st.success() {
        bail!("`{fb} get_staged` failed");
    }
    let raw = fs::read(&tmp).with_context(|| format!("read {}", tmp.display()))?;
    let _ = fs::remove_file(&tmp);
    let kept: Vec<u8> = raw.into_iter().filter(|&b| b != 0).collect();
    Ok(String::from_utf8_lossy(&kept).into_owned())
}

/* ---------------------------------------------------------------- panic */

/// The last panic block of a kernel log: from the last line that starts a panic to the end.
fn panic_block(log: &str) -> Option<String> {
    let lines: Vec<&str> = log.lines().collect();
    let start = lines.iter().rposition(|l| l.contains("panic(cpu") || l.contains("Kernel panic") || l.contains("panic: "))?;
    Some(lines[start..].join("\n") + "\n")
}

fn panic_cmd(log: Option<PathBuf>, out: &Path, no_sym: bool, sym_args: &[String]) -> Result<ExitCode> {
    let text = match &log {
        Some(p) => String::from_utf8_lossy(&fs::read(p).with_context(|| format!("read {}", p.display()))?).into_owned(),
        None => {
            let t = fastboot_log(false, 60)?;
            let raw = out.join(format!("lastlog-{}.txt", stamp()));
            write_file(&raw, t.as_bytes())?;
            eprintln!("s20ctl: last run's log -> {}", raw.display());
            t
        }
    };
    let Some(block) = panic_block(&text) else {
        println!("no panic in this log (the last run ended without one, or the log was cut before it)");
        return Ok(ExitCode::from(3));
    };
    let file = out.join(format!("panic-{}.txt", stamp()));
    write_file(&file, block.as_bytes())?;
    print!("{block}");
    eprintln!("s20ctl: panic block -> {}", file.display());
    if no_sym {
        return Ok(ExitCode::SUCCESS);
    }
    if find_tool("oneios-tool").is_none() {
        eprintln!("s20ctl: oneios-tool is not installed, so the frames stay unnamed (see tools/s20ctl/README.md)");
        return Ok(ExitCode::SUCCESS);
    }
    // oneios-tool's symbolizer was written for xnuhost logs and a kernel.kc collection; on Jesvi's plain XNU
    // image give it the kernel with -- --kernel PATH (see `oneios-tool sym kernel --help`).
    let mut args: Vec<String> = vec!["sym".into(), "kernel".into(), file.to_string_lossy().into_owned()];
    args.extend(sym_args.iter().cloned());
    passthrough("oneios-tool", &args)
}

/* ---------------------------------------------------------------- rwlogd (iOS running) */

/// rwlogd's address: --host, else $Y2S_IP, else the USB network's; port 8080 unless one is given (HOST:PORT,
/// e.g. through a port forward).
fn host_of(h: Option<String>) -> String {
    let h = h.or_else(|| std::env::var("Y2S_IP").ok().filter(|s| !s.is_empty())).unwrap_or_else(|| DEFAULT_HOST.into());
    if h.contains(':') { h } else { format!("{h}:{RWLOGD_PORT}") }
}

fn http_get(host: &str, path: &str, timeout: u64) -> Result<ureq::Response> {
    let url = format!("http://{host}{path}");
    // ureq's error already names the URL
    Ok(ureq::get(&url).timeout(Duration::from_secs(timeout)).call()?)
}

fn body(resp: ureq::Response) -> Result<Vec<u8>> {
    let mut b = Vec::new();
    resp.into_reader().read_to_end(&mut b)?;
    Ok(b)
}

fn whole_log(host: &str, out: Option<&Path>) -> Result<ExitCode> {
    let b = body(http_get(host, "/log", 60)?)?;
    if let Some(p) = out {
        write_file(p, &b)?;
    }
    std::io::stdout().write_all(&b)?;
    Ok(ExitCode::SUCCESS)
}

/// rwlogd's /tail: send the totals seen so far, get what came after, and the new totals in X-Log-Total / X-Dmesg-Total.
fn follow_log(host: &str, out: Option<&Path>) -> Result<ExitCode> {
    eprintln!("== following http://{host} (Ctrl-C ends) ==");
    let mut file = match out {
        Some(p) => {
            if let Some(d) = p.parent().filter(|d| !d.as_os_str().is_empty()) {
                fs::create_dir_all(d)?;
            }
            Some(fs::OpenOptions::new().create(true).append(true).open(p)?)
        }
        None => None,
    };
    let (mut lt, mut dt, mut first) = (0u64, 0u64, true);
    let mut stdout = std::io::stdout();
    loop {
        match http_get(host, &format!("/tail?log={lt}&dmesg={dt}"), 20) {
            Ok(resp) => {
                let nl = resp.header("X-Log-Total").and_then(|v| v.trim().parse().ok());
                let nd = resp.header("X-Dmesg-Total").and_then(|v| v.trim().parse().ok());
                let b = body(resp)?;
                let shown = if first && b.len() > 4000 { &b[b.len() - 4000..] } else { &b[..] };
                first = false;
                stdout.write_all(shown)?;
                stdout.flush()?;
                if let Some(f) = file.as_mut() {
                    f.write_all(shown)?;
                }
                lt = nl.unwrap_or(lt);
                dt = nd.unwrap_or(dt);
            }
            Err(e) => eprintln!("s20ctl: {e:#} (retrying)"),
        }
        sleep(Duration::from_secs(1));
    }
}

fn menu(host: &str, to: u32, name: &str) -> Result<ExitCode> {
    http_get(host, &format!("/menu?to={to}"), 10)
        .with_context(|| format!("the phone did not answer on http://{host}/menu (is iOS up and reachable?)"))?;
    println!("asked {host} for {name}");
    Ok(ExitCode::SUCCESS)
}

/* ---------------------------------------------------------------- the wrapped CLIs */

fn prepend(first: &str, rest: Vec<String>) -> Vec<String> {
    std::iter::once(first.to_string()).chain(rest).collect()
}

fn install_hint(tool: &str) -> &'static str {
    match tool {
        "op10tool" if cfg!(windows) => "Linux/macOS only: install it in WSL (tools/s20ctl/README.md)",
        "oneios-tool" if cfg!(windows) => "Linux/macOS only: install it in WSL (tools/s20ctl/README.md)",
        "op10tool" => "cargo install --git https://github.com/akshaynexus/iOSPlus10 op10tool",
        "oneios-tool" => "cargo install --git https://github.com/akshaynexus/OneiOS oneios-tool",
        _ => "",
    }
}

/// Where a wrapped CLI runs. op10tool and oneios-tool build for Linux and macOS only (Unix file APIs,
/// sha2-asm), so on Windows they are installed in WSL and run there: `~/.cargo/bin/<tool>` of the default
/// distribution, or of `$S20CTL_WSL_DISTRO`.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Runner {
    Native,
    Wsl,
}

fn find_tool(tool: &str) -> Option<Runner> {
    if on_path(tool) {
        Some(Runner::Native)
    } else if cfg!(windows) && wsl_command(&["test", "-x"], tool, &[]).status().map(|s| s.success()).unwrap_or(false) {
        Some(Runner::Wsl)
    } else {
        None
    }
}

/// `wsl.exe [-d DISTRO] -e sh -c '<pre> "$HOME/.cargo/bin/$0" "$@"' TOOL ARGS...`; WSL starts in the
/// Windows working directory (/mnt/c/...), so relative paths keep working.
fn wsl_command(pre: &[&str], tool: &str, args: &[String]) -> Command {
    let mut c = Command::new("wsl.exe");
    if let Ok(d) = std::env::var("S20CTL_WSL_DISTRO") {
        if !d.is_empty() {
            c.args(["-d", &d]);
        }
    }
    let script = format!("{} \"$HOME/.cargo/bin/$0\" \"$@\"", if pre.is_empty() { "exec".to_string() } else { pre.join(" ") });
    c.args(["-e", "sh", "-c", &script, tool]);
    c.args(args.iter().map(|a| to_wsl_arg(a)));
    c
}

/// A Windows path as WSL sees it: `C:\x\y` -> `/mnt/c/x/y` (also after `--opt=`), and `logs\f.txt` -> `logs/f.txt`
/// when that file exists. Anything else goes through unchanged.
fn to_wsl_arg(a: &str) -> String {
    fn drive(p: &str) -> Option<String> {
        let b = p.as_bytes();
        (b.len() >= 3 && b[0].is_ascii_alphabetic() && b[1] == b':' && (b[2] == b'\\' || b[2] == b'/'))
            .then(|| format!("/mnt/{}/{}", (b[0] as char).to_ascii_lowercase(), p[3..].replace('\\', "/")))
    }
    if let Some(p) = drive(a) {
        return p;
    }
    if let Some((k, v)) = a.split_once('=') {
        if let Some(p) = drive(v) {
            return format!("{k}={p}");
        }
    }
    if a.contains('\\') && Path::new(a).exists() {
        return a.replace('\\', "/");
    }
    a.to_string()
}

fn passthrough(tool: &str, args: &[String]) -> Result<ExitCode> {
    let mut cmd = match find_tool(tool) {
        Some(Runner::Native) => {
            let mut c = Command::new(tool);
            c.args(args);
            c
        }
        Some(Runner::Wsl) => wsl_command(&[], tool, args),
        None => bail!("`{tool}` is not installed: {} (pinned revisions in tools/s20ctl/README.md)", install_hint(tool)),
    };
    let st = cmd.status().with_context(|| format!("run {tool}"))?;
    Ok(match st.code() {
        Some(c) => ExitCode::from(c.clamp(0, 255) as u8),
        None => ExitCode::FAILURE,
    })
}

fn on_path(tool: &str) -> bool {
    Command::new(tool).arg("--version").stdout(Stdio::null()).stderr(Stdio::null()).status().is_ok()
}

fn doctor(host: &str) -> Result<ExitCode> {
    let fb = fastboot();
    for (name, bin, why) in [
        ("fastboot", fb.as_str(), "boot-log, panic (Log access mode)"),
        ("adb", "adb", "phone (oneios-tool phone)"),
        ("op10tool", "op10tool", "op10, ctl usb"),
        ("oneios-tool", "oneios-tool", "panic symbols, phone, oneios"),
    ] {
        let found = if name == "op10tool" || name == "oneios-tool" {
            find_tool(bin)
        } else {
            on_path(bin).then_some(Runner::Native)
        };
        let state = match found {
            Some(Runner::Native) => "ok",
            Some(Runner::Wsl) => "ok (WSL)",
            None => "missing",
        };
        let hint = if found.is_some() { String::new() } else { format!("  -> {}", install_hint(name)) };
        println!("{:<12} {:<9} {why}{hint}", name, state);
    }
    let phone = match http_get(host, "/", 4) {
        Ok(_) => format!("rwlogd answers at {host} (iOS is up)"),
        Err(_) => format!("rwlogd not reachable at {host} (iOS down, or another address: --host / Y2S_IP)"),
    };
    println!("{phone}");
    Ok(ExitCode::SUCCESS)
}

/* ---------------------------------------------------------------- files */

fn stamp() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

fn write_file(p: &Path, b: &[u8]) -> Result<()> {
    if let Some(d) = p.parent().filter(|d| !d.as_os_str().is_empty()) {
        fs::create_dir_all(d).with_context(|| format!("create {}", d.display()))?;
    }
    fs::write(p, b).with_context(|| format!("write {}", p.display()))
}

#[cfg(test)]
mod tests {
    use super::panic_block;

    #[test]
    fn cuts_the_last_panic() {
        let log = "boot\npanic(cpu 0 caller 0x1): first\nx\nreboot\npanic(cpu 3 caller 0x2): second\nframe 0\n";
        assert_eq!(panic_block(log).unwrap(), "panic(cpu 3 caller 0x2): second\nframe 0\n");
    }

    #[test]
    fn windows_paths_for_wsl() {
        use super::to_wsl_arg;
        assert_eq!(to_wsl_arg(r"C:\Users\x\kernel.macho"), "/mnt/c/Users/x/kernel.macho");
        assert_eq!(to_wsl_arg("D:/out/kc"), "/mnt/d/out/kc");
        assert_eq!(to_wsl_arg(r"--kernel=C:\k\xnu.macho"), "--kernel=/mnt/c/k/xnu.macho");
        assert_eq!(to_wsl_arg("--slide"), "--slide");
        assert_eq!(to_wsl_arg("0xfffffff007000000"), "0xfffffff007000000");
        assert_eq!(to_wsl_arg(r"no\such\file"), r"no\such\file");
    }

    #[test]
    fn no_panic() {
        assert!(panic_block("clean boot\nSpringBoard up\n").is_none());
    }
}
