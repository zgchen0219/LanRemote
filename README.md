<div align="center">
  <img src="docs/assets/banner.svg" alt="LanRemote — E2E-Encrypted LAN &amp; WAN P2P Remote Desktop + SSH Tunnel" width="100%" />

  <p>
    <strong>English</strong> · <a href="README_ZH.md">简体中文</a> · <a href="docs/DEPLOYMENT.md">Deployment &amp; Build Guide</a> · <a href="docs/DEPLOY_GUIDE.md">Relay Tuning</a> · <a href="https://github.com/zgchen0219/LanRemote/releases">Releases</a>
  </p>

  <p>
    <a href="https://github.com/zgchen0219/LanRemote/releases/latest"><img src="https://img.shields.io/github/v/release/zgchen0219/LanRemote?style=flat-square&color=1d3f55" alt="Latest Release" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-6ee7c8?style=flat-square&labelColor=13263c" alt="MIT License" /></a>
    <img src="https://img.shields.io/badge/platform-macOS%2012.3%2B%20%7C%20Ubuntu%2022.04%2F24.04-2d5674?style=flat-square" alt="Platforms" />
    <img src="https://img.shields.io/badge/display-Wayland%20%26%20X11%20%7C%20Metal-1d3f55?style=flat-square" alt="Display Backends" />
    <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square" alt="C++20" />
    <img src="https://img.shields.io/badge/transport-TLS%201.3%20%7C%20QUIC%20(picoquic)-13263c?style=flat-square" alt="Transport" />
  </p>
</div>

---

**LanRemote** is a lightweight, end-to-end encrypted remote desktop and SSH tunnel built in **C++20** specifically for **macOS ↔ Ubuntu (Wayland & X11)** developer workflows. A single binary serves as both **Host** and **Viewer**, prioritizing zero-config LAN connections and automatically upgrading to **P2P QUIC** or a **2 MB blind-encrypted relay** over WAN.

> **Why the name `LanRemote`?** It started as a zero-lag LAN remote desktop for Mac + Ubuntu workstations and evolved into a full **LAN + WAN P2P/QUIC remote desktop + VS Code Remote-SSH tunnel**—while keeping LAN-grade latency and zero-bloat self-hosting.

---

## Why LanRemote?

- **2 MB Self-Hosted Signal & Blind Relay — No Docker, Coturn, or Database**  
  The standalone C++ `lanremote-signal` server consumes **`< 2 MB` RAM** (systemd-capped at `24 MB / 30% CPU`) and only requires **2 UDP ports (`17891`, `17892`)**. LAN and WAN P2P sessions send **zero traffic** through the server; symmetric-NAT fallback reuses UDP `17891` to forward raw `picoquic` ciphertext—the server never decrypts a single pixel or byte.
- **Bypass Clash / TUN Global Proxies Automatically**  
  Running a TUN-mode proxy (Clash Verge, Mihomo, etc.) normally breaks UDP NAT hole-punching. LanRemote binds **only its own WAN UDP socket** directly to your active physical NIC (`IP_BOUND_IF` on macOS, non-root `SO_BINDTODEVICE` on Linux ≥ 5.7)—zero system routing table modifications, zero interference with other apps.
- **Built-in Trusted SSH & VS Code Remote-SSH Tunnel**  
  Tunnel OpenSSH and **VS Code Remote-SSH** over the exact same LAN TLS 1.3 / WAN QUIC P2P & blind-relay path (`--ssh-proxy` + `--headless-host --ssh-only`), with built-in `~/.ssh/config` generation and trusted-certificate-only access—no need to expose port `22`.
- **Native Wayland & macOS End-to-End Zero-Copy 60 FPS**  
  - **macOS:** ScreenCaptureKit → VideoToolbox H.264 → Metal zero-copy rendering.  
  - **Ubuntu:** Wayland Portal (persistent token) + PipeWire + VAAPI DMA-BUF (`async_depth=1`) + `libei` EIS input (plus full X11 XShm/XDamage/XTest support).  
  - **Sharp Code & Docs:** Sends a crisp IDR refresh frame when the screen settles before dropping idle framerate, paired with a VSync frame pacer and hysteresis ABR.
- **Seamless Bidirectional File Drag-and-Drop & Rich Clipboard**  
  Drag files directly from your local desktop into a remote window (with live target window highlight) or **drag files out of a remote window back to your local machine** (AppKit file promises on macOS, XDND on X11, paste fallback on Wayland). Syncs text, **PNG images**, and files (≤ 50 MiB) seamlessly via system copy/paste.
- **Remote Privacy Mode with Crash-Proof Watchdog**  
  Black out the remote Host display, lock local keyboard/mouse input, and auto-mute system audio during sensitive sessions. An independent watchdog process (`--privacy-watchdog`) automatically restores macOS/Linux KMS gamma LUTs, input, and audio if the Host crashes or disconnects unexpectedly.

---

## How It Compares

| Feature | **LanRemote** | RustDesk | CrossDesk | Sunshine + Moonlight |
| :--- | :--- | :--- | :--- | :--- |
| **Target Workflow** | **macOS ↔ Ubuntu dev & office** | General cross-platform | Full ecosystem (Web/Mobile/Wall) | Game streaming |
| **Self-Hosted Server Footprint** | **`< 2 MB` single binary, 2 UDP ports** | `hbbs` + `hbbr` (multiple TCP/UDP ports) | Server + SQLite + Coturn + port range | Not designed for WAN relay |
| **Relay Privacy** | **E2E QUIC ciphertext only (blind relay)** | Encrypted relay | SRTP / TURN relay | N/A |
| **Bypass Clash / TUN Proxy** | **Built-in per-socket NIC bind** | Manual routing / TUN rules | Manual routing / TUN rules | N/A |
| **Built-in SSH / VS Code Tunnel** | **Native (`--ssh-proxy` / `--ssh-only`)** | No | No | No |
| **Wayland + PipeWire + EIS** | **Native DMA-BUF + persistent Portal** | Partial / evolving | X11 + Portal | KMS / Wayland |
| **Seamless Bi-Dir File Drag-Out** | **Native AppKit / XDND + target highlight** | File manager window | Dual-pane manager + FUSE clipboard | No |
| **Remote Privacy + Crash Watchdog** | **Yes (independent watchdog process)** | Platform-dependent | Yes (Win virtual display) | No |
| **Windows / Web / Mobile / Audio** | Not yet (focused on macOS + Ubuntu) | Yes | Yes | Moonlight clients + Audio |

---

## Architecture

<div align="center">
  <img src="docs/assets/architecture.svg" alt="LanRemote Transport and Zero-Copy Pipeline Architecture" width="100%" />
</div>

1. **Connection Arbitration (`ConnectionArbiter`)**: Entering a LAN `IP:port`, WAN Short ID (`XXX-XXX-XXXX`), or Device Card (`lanremote://wan/...`) races LAN discovery first (`200 ms` priority for `LAN-TLS`), then seamlessly connects via E2E-encrypted `picoquic + picotls` (`WAN-IPv6` / `WAN-IPv4` P2P), falling back to the blind ciphertext relay only if symmetric NAT blocks P2P.
2. **Zero-Trust Pairing**: Full **SHA-256 certificate fingerprint (TOFU)** + 6-digit PIN on first connection. WAN defaults to **trusted devices only** (with an optional temporary PIN toggle for remote first-time pairing). All secrets and tokens are stored locally with `0600` permissions.

---

## 60-Second Quick Start

### 1. Install Desktop Client (macOS 15+ Apple Silicon / Ubuntu 22.04 & 24.04 x86_64)

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh
./update_lanremote.sh
```

> Use `./update_lanremote.sh --skip-wan-setup` for LAN-only use. Intel Macs, macOS 12.3–14, and Linux ARM64 can build cleanly from source—see the [Full Deployment & Build Guide](docs/DEPLOYMENT.md).

### 2. Optional: Self-Host the 2 MB WAN Signal & Blind Relay Server (Linux x86_64 + systemd)

Open inbound **UDP `17891` and `17892`** in your cloud security group, then run:

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
chmod +x deploy_signal_server.sh
sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP"

# Export the 64-character hex PSK to paste into your clients
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 3. Connect via VS Code Remote-SSH / OpenSSH (No Exposed Port 22)

```bash
# On Ubuntu Host (GUI or headless --ssh-only build):
lanremote --headless-host --ssh-only --ssh-port 22

# On macOS / Linux Client (~/.ssh/config, or auto-generated from the GUI):
# Host ubuntu-dev
#   HostName lanremote-ubuntu-dev
#   User your-user
#   ProxyCommand "/Applications/LanRemote.app/Contents/MacOS/lanremote" --ssh-proxy --device XXX-XXX-XXXX --mode auto
ssh ubuntu-dev
```

---

## CLI Reference

```bash
lanremote                                  # Launch desktop GUI (Host + Viewer)
lanremote --version                        # Print version
lanremote --discover                       # Scan LAN hosts via mDNS (3 s)
lanremote --wan-id                         # Print WAN Short ID & full SHA-256 Device Card

# Trusted SSH ProxyCommand (for OpenSSH & VS Code Remote-SSH)
lanremote --ssh-proxy --device <TARGET> [--mode auto|lan|wan] [--timeout 15]

# Headless Host (Desktop Host or GUI-less --ssh-only Host)
lanremote --headless-host --pin <6_DIGITS> [--port 17890] [--ssh-tunnel 1] [--wan-bypass-tun 1]
lanremote --headless-host --ssh-only [--port 17890] [--ssh-port 22] \
  [--signal-server <IP>] [--signal-psk-file /path/to/signal.psk]

# Trust Store Management
lanremote --trust-add <FINGERPRINT_OR_CARD> [--name <NAME>]
lanremote --trust-list
lanremote --trust-remove <FINGERPRINT_OR_PREFIX>

# WAN NAT / Signaling Diagnostics
lanremote --wan-probe --signal-server <IP> --signal-psk-file /path/to/signal.psk \
  [--wan-id <SHORT_ID_OR_CARD>] [--wan-bypass-tun 1] [--wan-wait 30]
```

---

## Documentation

- [Deployment, Source Build & Troubleshooting Guide (English)](docs/DEPLOYMENT.md)
- [完整部署、源码编译与排障指南 (简体中文)](docs/DEPLOYMENT_ZH.md)
- [Signal Server Relay Bandwidth Tuning](docs/DEPLOY_GUIDE.md)

## Roadmap

- [ ] H.265 (HEVC) hardware encode/decode for lower WAN/relay bandwidth
- [ ] System audio streaming (Opus) via ScreenCaptureKit & PipeWire
- [ ] Folder drag-and-drop & on-demand large clipboard file transfer

## License

Released under the [MIT License](LICENSE).
