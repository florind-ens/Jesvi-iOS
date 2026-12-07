# s20ctl: one debug entry point for Jesvi iOS on the Galaxy S20

`s20ctl` puts the port's debug paths behind one command. It reimplements nothing: each subcommand calls the tool
that already does the job.

| Command | What it does | Calls |
| --- | --- | --- |
| `s20ctl boot-log [--loader] [--out FILE]` | the last run's kernel log (or the loader's own log) from the loader's **Log access (USB)** mode | `fastboot oem lastlog` / `oem log`, `fastboot get_staged` (as `./x1slte.sh ulog`, `tools/logs/get-logs.sh`) |
| `s20ctl panic [--log FILE] [-- SYM ARGS]` | the last panic block of that log, written to `logs/panic-<time>.txt`, then its frames named | `boot-log`, then `oneios-tool sym kernel` |
| `s20ctl log [--follow] [--host H]` | the kernel console while iOS runs (USB network or Wi-Fi) | rwlogd on the phone: `:8080/log`, `:8080/tail` (as `./x1slte.sh wlog` / `wtail`) |
| `s20ctl ctl ping \| log-access \| download-mode` | is rwlogd up; leave iOS for Log access or Download Mode | rwlogd `/`, `/menu?to=1`, `/menu?to=3` |
| `s20ctl ctl usb ARGS` | a negroni-style USB command server (UDP 5141), for a kernel that carries one | `op10tool ctl` |
| `s20ctl phone ARGS` | adb staging, sums, sparse writes | `oneios-tool phone` |
| `s20ctl op10 ARGS`, `s20ctl oneios ARGS` | the two CLIs unchanged | `op10tool`, `oneios-tool` |
| `s20ctl doctor` | which of fastboot, adb, op10tool, oneios-tool are installed; does the phone answer | |

The phone's address is `--host`, else `$Y2S_IP`, else `10.77.0.2` (the USB cable's network, `usb_ecm=1`), on
port 8080 unless given as `HOST:PORT` (a port forward). `$FASTBOOT` picks another fastboot.

Checked on Windows (2026-12-07, llvm-mingw toolchain): unit tests, `doctor`, `panic --log`, and `log`, `log --follow`,
`ctl ping|log-access|download-mode` against a stand-in rwlogd serving `/log`, `/tail` (with `X-Log-Total`) and
`/menu`. Not yet run against the phone.

## Build and install

```sh
cargo install --path tools/s20ctl
# the wrapped CLIs (MIT), pinned to the commits this was written against:
cargo install --git https://github.com/akshaynexus/iOSPlus10 --rev 146e889430bab755329dde7104cc0fa002f44bfb op10tool
cargo install --git https://github.com/akshaynexus/OneiOS  --rev ca1ee890d8f4b9d6824738330b321d195e8fd1e6 oneios-tool
```

`ureq` is built without TLS (rwlogd is plain HTTP), so the crate needs no C compiler of its own; a Rust toolchain
that can link (Xcode's on macOS, MSVC Build Tools or llvm-mingw on Windows) is enough.

### Windows: the two wrapped CLIs run in WSL

`op10tool` and `oneios-tool` build for Linux and macOS only (`op10tool` uses `std::os::unix` and
`SEEK_DATA`/`SEEK_HOLE`; `oneios-tool` pulls `sha2-asm`, which refuses Windows targets). On Windows, install them in
WSL; `s20ctl` (a native Windows program) runs them from WSL's `~/.cargo/bin` when they are not on the Windows
PATH, turning `C:\...` arguments into `/mnt/c/...`. `s20ctl doctor` shows them as `ok (WSL)`.
`$S20CTL_WSL_DISTRO` picks a distribution other than the default one.

```sh
# in WSL (Ubuntu): rustup, then the two tools. op10tool from a checkout without submodules: cargo's own
# submodule checkout of iOSPlus10 fails on Windows paths, and op10tool needs none of them.
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal
. "$HOME/.cargo/env"
git clone --no-recurse-submodules https://github.com/akshaynexus/iOSPlus10 ~/src/iOSPlus10
git -C ~/src/iOSPlus10 checkout 146e889430bab755329dde7104cc0fa002f44bfb
cargo install --locked --path ~/src/iOSPlus10/tools/op10tool
cargo install --locked --git https://github.com/akshaynexus/OneiOS --rev ca1ee890d8f4b9d6824738330b321d195e8fd1e6 oneios-tool
```

`s20ctl phone` through WSL needs adb inside WSL to reach the phone (usbipd-win, or WSL's mirrored networking with
the Windows adb server); fastboot, `boot-log`, `log` and `ctl` stay on the Windows side.

## Limits (not yet checked on the phone)

- `panic`: `oneios-tool sym kernel` was written for OneiOS's xnuhost logs and a `kernel.kc` collection. Jesvi
  boots a plain XNU image (`xnu/mkxnuimg.py`), so pass its kernel and an index folder by hand
  (`s20ctl panic -- --kernel PATH --index DIR`, see `oneios-tool sym kernel --help`; outside a OneiOS checkout it
  stops with "give --index DIR"). The raw panic block is always written first, whatever the symbolizer does.
  Jesvi's kernel builds are on the Mac build host, so naming frames needs that `xnu.macho` copied over.
- `ctl usb`: Jesvi's kernel has no UDP 5141 command server today; the phone is controlled through rwlogd.
- The iOSPlus10 boot-log ring (`op10tool bootlog`, patch 0367) needs that kernel patch; Jesvi keeps the last run's
  log through the loader (`oem lastlog`) instead, which is what `boot-log` reads.

## Credits

`op10tool` (akshaynexus/iOSPlus10, MIT) and `oneios-tool` (akshaynexus/OneiOS, MIT) are called as installed
programs, not copied. Crates: `clap`, `anyhow`, `ureq` (MIT/Apache-2.0).
