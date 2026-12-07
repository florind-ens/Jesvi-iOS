# Agent notes for this fork

This is `florind-ens/Jesvi-iOS`, a fork of `jesvi-eulah/Jesvi-iOS` (Jesvi iOS 16.5 on the Galaxy S20, x1slte,
SM-G980F, Exynos 990, Mali-G77 MP11). Port work goes on the `s20-port` branch; `main` follows upstream
(`git fetch upstream && git merge --ff-only upstream/main`, or `gh repo sync`). The project's own docs start at
`README.md` and `docs/README.md`; the S20 notes are in `docs/devices/x1slte/`.

## iOSOnAnd tracker

This port's per-phone status is on the iOSOnAnd tracker (https://hackios.appaiproxy.com/device/s20), repo
florind-ens/Jesvi-iOS, phone `s20` (upstream jesvi-eulah maintains that page's rows).
Follow the `iosonand-tracker` skill (`.claude/skills/iosonand-tracker/SKILL.md`; latest at https://hackios.appaiproxy.com/SKILL.md):
- keep `cli.mjs` outside the repo (`~/.local/share/iosonand/cli.mjs`) and read/verify its sha256 before running;
- ask the user once how tracker updates and release posts should go (`auto`, `ask`, `off` in `~/.config/iosonand/agent-prefs.json`) and update after a phone boot or release as they chose;
- always ask and show the file and caption before uploading any image or video (`--photo`, `media-upload`, `update` with files), even when updates are set to `auto`;
- never include personal data, vendor files or keys, and only claim what a log, capture or pushed doc shows;
- ask before changing a row another maintainer set; cite a pushed commit or doc as `--source`, never a local path.

## Languages and crates

Do not rewrite logic that already exists in a popular Rust library or in a reference repo's crate.
- Popular crates.io libraries first for standard formats and protocols (`uefi`, `android-sparse`, `lzfse_rust`,
  `lzma-rs`, `flate2`, `zip`, `plist`, `simple_asn1`, `object`, `goblin`, `gimli`, `addr2line`,
  `macos-unifiedlogs`, `ureq`, `clap`, ...).
- akshaynexus/OneiOS library crates (MIT) as Cargo git dependencies pinned to a commit, e.g.
  `oneios-image = { git = "https://github.com/akshaynexus/OneiOS", rev = "<commit>" }`: host tooling under
  `tools/oneios-tool/crates/*` (`oneios-image`, `oneios-ios`, `oneios-sym`, `oneios-ksym`, `oneios-log`,
  `oneios-ioslog`, `oneios-a64`, `oneios-phone`, ...) and the on-device runtime under `runtime/*`.
  Example: arm64e PAC lowering for iOS 27 is `oneios-a64`; do not grow a second copy of it.
- Existing CLIs installed with Cargo instead of reimplemented (on Windows: in WSL, see tools/s20ctl/README.md): `op10tool` (akshaynexus/iOSPlus10) and
  `oneios-tool` (akshaynexus/OneiOS); `tools/s20ctl` wraps both.
- New code only when nothing above covers it, in Rust (tools, loaders, UEFI apps with `uefi`, daemons, driver
  logic behind a thin C/C++ shim). C or C++ only where Rust cannot go: XNU itself, IOKit's C++ interfaces, patches
  to existing C/C++ code, vendor ABIs. No Python in anything that ships or runs on the phone; Python is fine for
  small dev scripts.
- Check each license before copying (most Linux drivers are GPL: a reference, not a source); credit what you reuse.

## Debugging

`tools/s20ctl` is the one entry point (README there): `s20ctl boot-log` (the last run over fastboot Log access),
`s20ctl panic`, `s20ctl log --follow` (rwlogd on :8080), `s20ctl ctl log-access|download-mode`, `s20ctl phone`,
`s20ctl doctor`. Add new debug paths as subcommands there.

## Windows checkouts

Upstream's `docs/devices/x1slte/camera/aux.md` is renamed `aux-cameras.md` on this branch: `AUX` is a reserved
device name on Windows and git for Windows cannot index it. Keep reserved names (`CON`, `PRN`, `AUX`, `NUL`,
`COM1`-`9`, `LPT1`-`9`) out of new paths.

## Safety

Ask before anything that flashes, wipes or reboots the phone into another mode, and before any upload.
