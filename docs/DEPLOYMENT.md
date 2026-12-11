# LanRemote Deployment & Build Guide

[Back to README](../README.md) · [简体中文部署文档](DEPLOYMENT_ZH.md) · [Relay Bandwidth Tuning](DEPLOY_GUIDE.md)

---

## Table of Contents

- [Platform Support Matrix](#platform-support-matrix)
- [1. macOS Client Deployment](#1-macos-client-deployment)
- [2. Ubuntu 22.04 / 24.04 Client Deployment](#2-ubuntu-2204--2404-client-deployment)
- [3. Self-Hosted Linux Signal & Blind Relay Server](#3-self-hosted-linux-signal--blind-relay-server)
- [4. Headless / CI Build & Tests (No GUI)](#4-headless--ci-build--tests-no-gui)
- [5. First-Time Pairing, WAN Diagnostics & Troubleshooting](#5-first-time-pairing-wan-diagnostics--troubleshooting)
- [6. Trusted SSH / VS Code Remote-SSH Setup](#6-trusted-ssh--vs-code-remote-ssh-setup)

---

## Platform Support Matrix

| Target Platform / Role | Recommended Method | Notes |
| :--- | :--- | :--- |
| **macOS 15+ (Apple Silicon M1–M4)** | GitHub Release one-line script (DMG) | No git clone needed; automatic SHA-256 verification & updates |
| **macOS 12.3–14 or Intel Mac** | Build from source + local DMG package | Matches local macOS SDK & Homebrew ABI |
| **Ubuntu 24.04 / 22.04 (x86_64, X11 & Wayland)** | GitHub Release one-line script (DEB) | Auto-resolves dependencies and desktop entry |
| **Other Linux (ARM64 / Debian / other Ubuntu)** | Build from source + DEB package | Supports both X11 and Wayland (`-DLANREMOTE_ENABLE_WAYLAND=OFF` optional) |
| **WAN Signal & Blind Relay Server (Linux x86_64 + systemd)** | GitHub Release one-line deploy script | Statically linked OpenSSL (`glibc 2.35+`), `< 2 MB` RSS, `MemoryMax=24M / CPUQuota=30%` |
| **WAN Signal Server (ARM64 / other Linux)** | `--from-source` deploy script | Single-core low-priority build; zero impact on co-located workloads |

> **Note:** For **LAN-only** usage, you only need the desktop clients (Sections 1 & 2)—no server required. For **cross-network WAN P2P + encrypted relay fallback**, deploy the lightweight signal server in Section 3 first.

---

## 1. macOS Client Deployment

### Option A: GitHub Release One-Line Installer (Recommended, Apple Silicon / macOS 15+)

```bash
# 1. Download and enable the updater/installer script
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh

# 2. Install (downloads DMG, verifies SHA-256, installs to /Applications/LanRemote.app)
./update_lanremote.sh
```

Optional flags:

```bash
# LAN-only setup (skip WAN signaling prompt)
./update_lanremote.sh --skip-wan-setup

# Pre-configure WAN signaling (saved locally with 0600 permissions)
./update_lanremote.sh --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk <64-char-hex-PSK>

# Pin a specific release version
./update_lanremote.sh --version v0.5.7
```

Verify and launch:

```bash
/Applications/LanRemote.app/Contents/MacOS/lanremote --version
open /Applications/LanRemote.app
```

**macOS Permissions (required when acting as Host):**
1. Open **System Settings → Privacy & Security** and grant `LanRemote`:
   - **Screen Recording** (or *Screen & System Audio Recording*)
   - **Accessibility**
2. Restart `LanRemote.app` after granting permissions.
3. If macOS Firewall is enabled, allow incoming connections for `LanRemote.app`.
4. If permissions become stale after an upgrade, reset TCC entries and re-enable:
   ```bash
   tccutil reset ScreenCapture com.lanremote.app && tccutil reset Accessibility com.lanremote.app
   ```

Upgrade & uninstall:

```bash
# Upgrade in place (preserves wan_config.json and trusted devices)
./update_lanremote.sh

# Uninstall
rm -rf /Applications/LanRemote.app
# Optional: remove local config & trust store
# rm -rf "$HOME/Library/Application Support/LanRemote"
```

### Option B: Build & Package from Source (Intel Mac / macOS 12.3–14 / Developers)

```bash
xcode-select --install
brew install cmake ninja pkg-config qt ffmpeg openssl@3 spdlog nlohmann-json python

git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_BUILD_TESTS=ON
cmake --build build -j4
QT_QPA_PLATFORM=offscreen ctest --test-dir build --output-on-failure

# Build standalone signed .app & .dmg
# To align deployment target with your local Homebrew ABI:
# LANREMOTE_MACOS_DEPLOYMENT_TARGET=$(sw_vers -productVersion | cut -d. -f1).0 packaging/macos/package_macos.sh
packaging/macos/package_macos.sh

codesign --verify --deep --strict dist/LanRemote.app
plutil -lint dist/LanRemote.app/Contents/Info.plist
rm -rf /Applications/LanRemote.app
ditto dist/LanRemote.app /Applications/LanRemote.app
open /Applications/LanRemote.app
```

---

## 2. Ubuntu 22.04 / 24.04 Client Deployment

### Option A: GitHub Release One-Line Installer (Recommended, x86_64)

```bash
sudo apt-get update && sudo apt-get install -y curl ca-certificates
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh
./update_lanremote.sh
```

LAN firewall rules (if UFW is enabled; replace `192.168.1.0/24` with your LAN subnet):

```bash
sudo ufw allow from 192.168.1.0/24 to any port 17890 proto tcp
sudo ufw allow from 192.168.1.0/24 to any port 5353 proto udp
```

Verify and launch:

```bash
lanremote --version
lanremote &
```

**X11 & Wayland notes:**
- **Wayland (Ubuntu default GNOME):** Click **"Authorize Screen Recording & Remote Control"** in the main window and approve the system Portal dialog. Persistent restore tokens are automatically saved with `0600` permissions to `~/.config/lanremote/wayland_portal.json`.
- **X11:** Run inside an active X11 desktop session with valid `DISPLAY` and `XAUTHORITY`.

### Option B: Build & Package DEB from Source (ARM64 / Custom Distros)

```bash
sudo apt-get update && sudo apt-get install -y git ca-certificates
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote

packaging/linux/build_ubuntu.sh --install-deps
packaging/linux/package_deb.sh
sudo apt-get install -y --reinstall "./dist/lanremote_$(build-ubuntu/lanremote --version | awk '{print $2}')_$(dpkg --print-architecture).deb"
lanremote &
```

Manual dependency list (equivalent to `build_ubuntu.sh --deps`):

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config python3-venv ca-certificates \
  qt6-base-dev libqt6opengl6-dev qt6-qpa-plugins qt6-wayland libgl1-mesa-dev \
  libavcodec-dev libavutil-dev libswscale-dev libssl-dev libspdlog-dev nlohmann-json3-dev \
  libasio-dev libgtest-dev libx11-dev libxext-dev libxdamage-dev libxfixes-dev libxtst-dev libxrandr-dev \
  libpipewire-0.3-dev libdbus-1-dev libva-dev libdrm-dev pipewire xdg-desktop-portal dpkg-dev desktop-file-utils

# Ubuntu 24.04+: install libei-dev for native Wayland EIS input injection
sudo apt-get install -y libei-dev
```

X11-only build (disables Wayland / PipeWire):

```bash
cmake -S . -B build-x11 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_ENABLE_WAYLAND=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-x11 -j4
QT_QPA_PLATFORM=offscreen ctest --test-dir build-x11 --output-on-failure
```

---

## 3. Self-Hosted Linux Signal & Blind Relay Server

`lanremote-signal` handles peer registration, NAT probing, and hole-punch coordination. **Zero media traffic touches the server when LAN or WAN P2P succeeds.** Only when symmetric NATs or strict firewalls block P2P does it automatically fall back to forwarding **end-to-end encrypted QUIC ciphertext** over the same **UDP `17891`** port.

- Hard systemd isolation: `MemoryMax=24M`, `CPUQuota=30%`, `Nice=19` (typical resident memory `< 2 MB`).
- Default relay budget: `24 Mbps` total across up to `4` concurrent sessions (`--relay-kbps` / `--relay-max-sessions`; set `--relay-kbps 0` to disable relay). See [Relay Bandwidth Tuning](DEPLOY_GUIDE.md).

### Step 1: Open Firewall / Security Group Ports

Allow inbound **UDP `17891`** and **UDP `17892`** in your cloud security group and host firewall:

```bash
# Ubuntu / Debian (UFW)
sudo ufw allow 17891/udp comment 'LanRemote signal primary'
sudo ufw allow 17892/udp comment 'LanRemote signal aux'

# CentOS / Rocky / AlmaLinux (firewalld)
# sudo firewall-cmd --permanent --add-port=17891/udp --add-port=17892/udp
# sudo firewall-cmd --reload
```

### Step 2A: One-Line Binary Deployment (Linux x86_64 + systemd, glibc 2.35+)

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
chmod +x deploy_signal_server.sh

sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP"
# Optional relay tuning (e.g. 3–5 Mbps VPS):
# sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP" --relay-kbps 3000 --relay-max-sessions 1

# Export the 64-character hex PSK (raw 32-byte binary on disk; do not cat directly)
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### Step 2B: Build from Source (ARM64 or Other Linux)

```bash
sudo apt-get update && sudo apt-get install -y git build-essential cmake ninja-build pkg-config libssl-dev python3
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote
sudo ./scripts/deploy_signal_server.sh --from-source --public-ip <YOUR_SERVER_PUBLIC_IP>
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### Step 3: Verify, Upgrade & Uninstall

```bash
sudo systemctl status lanremote-signal.service --no-pager
sudo ss -ulnp | grep -E '17891|17892'
sudo journalctl -u lanremote-signal.service -n 50 --no-pager

# Upgrade in place (preserves PSK, IP, and relay settings)
sudo ./deploy_signal_server.sh

# Uninstall
sudo systemctl disable --now lanremote-signal.service
sudo rm -f /etc/systemd/system/lanremote-signal.service /usr/local/bin/lanremote-signal
sudo systemctl daemon-reload
# sudo rm -rf /etc/lanremote
```

---

## 4. Headless / CI Build & Tests (No GUI)

Build core libraries, CLI (`--version`, `--discover`, `--wan-id`, `--wan-probe`, `--ssh-proxy`, `--headless-host --ssh-only`), and all unit tests without Qt:

```bash
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLANREMOTE_BUILD_GUI=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-headless -j4
ctest --test-dir build-headless --output-on-failure
```

---

## 5. First-Time Pairing, WAN Diagnostics & Troubleshooting

### LAN Pairing
1. Start LanRemote on the Host, enable Host mode, and grant screen/input permissions. Note the IP, port (`17890`), and 6-digit PIN.
2. On the Viewer, pick the discovered Host from the mDNS list (or enter `IP:17890`).
3. Verify the full **SHA-256 certificate fingerprint (TOFU)** and enter the 6-digit PIN. Check **"Remember device"** to add it to your Trust Store.

### WAN P2P Pairing & Diagnostics
1. Configure `<YOUR_SERVER_PUBLIC_IP>` and the 64-char hex PSK in **WAN Signaling Settings** on both machines and enable WAN mode.
2. **Recommended (Trust-first):** Pair once on LAN (or exchange device cards via `--trust-add`). Over WAN, enter the Host's **Short ID** (`XXX-XXX-XXXX`) or **Device Card** (`lanremote://wan/...`) to connect automatically.
3. **First-time pairing over WAN:** Temporarily check *"Allow untrusted WAN peers with 6-digit PIN"* on the Host, pair and trust, then uncheck it.
4. **CLI NAT / connectivity probe:**
   ```bash
   lanremote --wan-id
   lanremote --wan-probe --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk --wan-bypass-tun 1
   ```

### Downloading Behind a Proxy / Private Fork
```bash
https_proxy=http://127.0.0.1:7897 curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh
https_proxy=http://127.0.0.1:7897 ./update_lanremote.sh
```

### Local Config Paths (all secrets stored `0600`)
- **macOS client:** `~/Library/Application Support/LanRemote/`
- **Ubuntu client:** `~/.config/lanremote/`
- **Linux signal server:** `/etc/lanremote/`

---

## 6. Trusted SSH / VS Code Remote-SSH Setup

LanRemote lets you tunnel standard OpenSSH & **VS Code Remote-SSH** sessions over the same authenticated LAN TLS 1.3 / WAN QUIC P2P & blind-relay path—without exposing port 22 to the public internet.

1. **On the Host:** Ensure local `sshd` is running on `127.0.0.1:22`, and either enable SSH Tunnel in the GUI settings or start a headless SSH-only host:
   ```bash
   # Works even on a GUI-less server build (LANREMOTE_BUILD_GUI=OFF)
   lanremote --headless-host --ssh-only --ssh-port 22 \
     --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk
   ```
2. **Trust the Client** (only trusted fingerprints can open SSH tunnels):
   ```bash
   # On client: print device card
   lanremote --wan-id
   # On host: add client to trust store
   lanremote --trust-add "lanremote://wan/..." --name "my-macbook"
   ```
3. **Connect from Client:** Use the built-in SSH config helper in the LanRemote GUI, or add to `~/.ssh/config`:
   ```sshconfig
   Host ubuntu-dev
     HostName lanremote-ubuntu-dev
     User your-linux-user
     ProxyCommand "/Applications/LanRemote.app/Contents/MacOS/lanremote" --ssh-proxy --device XXX-XXX-XXXX --mode auto
   ```
   Then run `ssh ubuntu-dev` or open `ubuntu-dev` directly in **VS Code Remote-SSH**.
