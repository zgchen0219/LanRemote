# LanRemote 完整部署、构建与排障指南

[返回中文 README](../README_ZH.md) · [English Deployment Guide](DEPLOYMENT.md) · [中继限速与升级说明](DEPLOY_GUIDE.md)

---

## 目录

- [平台支持与部署方式总览](#平台支持与部署方式总览)
- [一、macOS 客户端完整部署](#一macos-客户端完整部署)
- [二、Ubuntu 22.04 / 24.04 客户端完整部署](#二ubuntu-2204--2404-客户端完整部署)
- [三、Linux 云服务器：自建公网信令与加密中继服务端](#三linux-云服务器自建公网信令与加密中继服务端)
- [四、无 GUI 环境构建与测试（CLI / CI）](#四无-gui-环境构建与测试cli--ci)
- [五、首次连接、公网联调与常用排障](#五首次连接公网联调与常用排障)
- [六、受信任 SSH / VS Code Remote-SSH 隧道配置](#六受信任-ssh--vs-code-remote-ssh-隧道配置)

---

## 平台支持与部署方式总览

| 目标平台 / 角色 | 推荐部署方式 | 备注 |
| --- | --- | --- |
| **macOS 15+（Apple Silicon M1–M4）** | GitHub Release 一键脚本（DMG） | 免克隆仓库、自动 SHA-256 校验与更新 |
| **macOS 12.3–14 或 Intel Mac** | 源码编译 + 本地打包 DMG | 按本机系统/依赖 ABI 本地构建 |
| **Ubuntu 24.04 / 22.04（x86_64，X11 & Wayland）** | GitHub Release 一键脚本（DEB） | 自动解析依赖并安装桌面入口 |
| **其他 Linux（ARM64 / Debian / 其他 Ubuntu 版本）** | 源码编译 + 打包安装 | 兼容 X11 与 Wayland（可按需关闭 Wayland） |
| **公网信令服务端（Linux x86_64 + systemd）** | GitHub Release 一键部署脚本 | 静态链接 OpenSSL（仅依赖 glibc 2.35+），`24MB / 30% CPU` 硬隔离，内置加密中继兜底 |
| **公网信令服务端（Linux ARM64 等其他架构）** | 仓库内 `--from-source` 编译部署 | 单核最低优先级编译，不干扰同机业务 |

> **说明**：如果只在**同一局域网**内使用，只需部署客户端（第一、二节），无需部署公网信令服务端；如需**跨公网 P2P 直连**，请先按第三节部署一台轻量级信令服务器，再在客户端填入服务器公网 IP 与共享密钥 PSK。

---

## 一、macOS 客户端完整部署

### 方式 A：GitHub Release 一键安装与更新（推荐，Apple Silicon / macOS 15+）

无需 `git clone`，在新 Mac 终端执行：

```bash
# 1. 下载一键安装/更新脚本并赋权
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh

# 2. 首次安装（自动下载 DMG、校验 SHA-256、安装到 /Applications/LanRemote.app 并引导配置公网信令）
./update_lanremote.sh
```

可选参数（按需使用）：

```bash
# 仅局域网使用（跳过首次公网信令交互配置）
./update_lanremote.sh --skip-wan-setup

# 首次安装时直接通过参数写入公网信令配置（仅以 0600 保存在本机）
./update_lanremote.sh --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk <64位十六进制PSK>

# 指定安装某个历史版本（默认 latest）
./update_lanremote.sh --version v0.5.7
```

安装完成后验证与启动：

```bash
/Applications/LanRemote.app/Contents/MacOS/lanremote --version
open /Applications/LanRemote.app
```

**macOS 首次部署系统权限与防火墙设置（作为被控端 Host 时必填）：**
1. 打开「系统设置 → 隐私与安全性」，分别授予 `LanRemote`：
   - **屏幕录制**（部分版本显示为「屏幕与系统音频录制」）
   - **辅助功能**
2. 若系统提示重启应用，退出后重新执行 `open /Applications/LanRemote.app`。
3. 若开启了 macOS 防火墙，在「系统设置 → 网络 → 防火墙 → 选项」中允许 `LanRemote.app` 接收传入连接。
4. 若升级版本后系统提示权限失效，可重置 TCC 授权后重新勾选：
   ```bash
   tccutil reset ScreenCapture com.lanremote.app && tccutil reset Accessibility com.lanremote.app
   ```

**后续升级与卸载：**

```bash
# 后续直接拉取最新版（自动保留本机 wan_config.json 与已信任设备）
./update_lanremote.sh

# 卸载应用（如需同时清理本机配置与信任记录，再删除 Application Support 目录）
rm -rf /Applications/LanRemote.app
# rm -rf "$HOME/Library/Application Support/LanRemote"
```

---

### 方式 B：从源码构建、打包并安装（Intel Mac / macOS 12.3–14 / 开发者）

```bash
# 1. 安装 Xcode Command Line Tools 与 Homebrew 依赖
xcode-select --install
brew install cmake ninja pkg-config qt ffmpeg openssl@3 spdlog nlohmann-json python

# 2. 克隆仓库
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote

# 3. 配置、编译并运行全量单元测试
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_BUILD_TESTS=ON
cmake --build build -j4
QT_QPA_PLATFORM=offscreen ctest --test-dir build --output-on-failure

# 4. 打包成独立 .app 与 .dmg（包含 Qt 框架与动态库并进行本地签名）
# 默认部署目标为 macOS 12.3；若本机 Homebrew 依赖仅支持当前系统版本，可显式对齐：
# LANREMOTE_MACOS_DEPLOYMENT_TARGET=$(sw_vers -productVersion | cut -d. -f1).0 packaging/macos/package_macos.sh
packaging/macos/package_macos.sh

# 5. 校验产物签名与版本
codesign --verify --deep --strict dist/LanRemote.app
plutil -lint dist/LanRemote.app/Contents/Info.plist
dist/LanRemote.app/Contents/MacOS/lanremote --version

# 6. 安装到 /Applications 并启动
rm -rf /Applications/LanRemote.app
ditto dist/LanRemote.app /Applications/LanRemote.app
open /Applications/LanRemote.app
```

> 提示：macOS 的屏幕录制与辅助功能权限绑定可执行程序标识，从 `./build/lanremote` 运行和从 `/Applications/LanRemote.app` 运行时可能需要分别授权。外部分发请使用 Developer ID 签名与公证流程。

---

## 二、Ubuntu 22.04 / 24.04 客户端完整部署

### 方式 A：GitHub Release 一键安装与更新（推荐，x86_64）

```bash
sudo apt-get update && sudo apt-get install -y curl ca-certificates
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh
./update_lanremote.sh
```

可选参数同 macOS（`--skip-wan-setup` / `--signal-server` / `--signal-psk`）。

局域网防火墙放行（如本机启用了 UFW，以 `192.168.1.0/24` 为例，请替换为实际可信局域网网段）：

```bash
sudo ufw allow from 192.168.1.0/24 to any port 17890 proto tcp
sudo ufw allow from 192.168.1.0/24 to any port 5353 proto udp
```

验证与启动：

```bash
lanremote --version
lanremote &
```

**X11 与 Wayland 使用提示：**
- **Wayland 桌面**（Ubuntu 默认 GNOME）：在主窗口点击「授权屏幕录制与远程控制」，在系统弹窗中允许远程控制并选择显示器。系统支持持久授权时会自动以 `0600` 权限保存令牌到 `~/.config/lanremote/wayland_portal.json`。
- **X11 桌面**：需在已登录的 X11 会话中运行，具备有效的 `DISPLAY` 与 Xauthority。

**后续升级与卸载：**

```bash
./update_lanremote.sh
# 卸载
sudo apt-get remove -y lanremote
# rm -rf "$HOME/.config/lanremote"
```

---

### 方式 B：从源码构建、打包 DEB 并安装（ARM64 / 其他版本 / 开发者）

```bash
sudo apt-get update && sudo apt-get install -y git ca-certificates
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote

# 自动安装依赖、编译并运行全量单测（Ubuntu 22.04 CMake < 3.24 时自动准备固定版本 CMake）
packaging/linux/build_ubuntu.sh --install-deps
packaging/linux/package_deb.sh
sudo apt-get install -y --reinstall "./dist/lanremote_$(build-ubuntu/lanremote --version | awk '{print $2}')_$(dpkg --print-architecture).deb"
lanremote &
```

手动安装依赖（与 `build_ubuntu.sh --deps` 一致，部分系统需先启用 `universe` 仓库）：

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config python3-venv ca-certificates \
  qt6-base-dev libqt6opengl6-dev qt6-qpa-plugins qt6-wayland libgl1-mesa-dev \
  libavcodec-dev libavutil-dev libswscale-dev libssl-dev libspdlog-dev nlohmann-json3-dev \
  libasio-dev libgtest-dev libx11-dev libxext-dev libxdamage-dev libxfixes-dev libxtst-dev libxrandr-dev \
  libpipewire-0.3-dev libdbus-1-dev libva-dev libdrm-dev pipewire xdg-desktop-portal dpkg-dev desktop-file-utils

# Ubuntu 24.04 及以上额外安装 libei-dev 以启用 Wayland EIS 高效输入通道：
sudo apt-get install -y libei-dev
```

若仅需 X11 后端（不编译 Wayland / PipeWire）：

```bash
cmake -S . -B build-x11 -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_ENABLE_WAYLAND=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-x11 -j4
QT_QPA_PLATFORM=offscreen ctest --test-dir build-x11 --output-on-failure
```

---

## 三、Linux 云服务器：自建公网信令与加密中继服务端

服务端 `lanremote-signal` 负责节点注册、撮合与 NAT 探测；**局域网与 P2P 直连成功时 0 流量经过服务器**，仅当双端对称 NAT 或严苛防火墙导致 P2P 打洞失败时，才自动在**同一个 UDP `17891` 端口**启用端到端 QUIC 加密中继兜底（服务器看不到任何明文内容）。服务由 systemd 隔离为 `MemoryMax=24M / CPUQuota=30% / Nice=19`，默认总中继限速 `24 Mbps`、最多 `4` 路并发，详见 [中继部署与升级说明](DEPLOY_GUIDE.md)。

### 步骤 1：放行服务器安全组 / 防火墙端口

在云厂商安全组和本机防火墙中放行 **入方向 UDP `17891` 与 `17892`**：

```bash
# Ubuntu / Debian (UFW)
sudo ufw allow 17891/udp comment 'LanRemote signal primary'
sudo ufw allow 17892/udp comment 'LanRemote signal aux'

# CentOS / Rocky / AlmaLinux (firewalld)
# sudo firewall-cmd --permanent --add-port=17891/udp --add-port=17892/udp
# sudo firewall-cmd --reload
```

### 步骤 2A：GitHub Release 一键部署（推荐，Linux x86_64 + systemd）

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
chmod +x deploy_signal_server.sh

# 首次部署（公网 IP 仅以 0600 保存在 /etc/lanremote/deploy.conf）
sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP"
# 3~5 Mbps 小带宽服务器可加：--relay-kbps 3000 --relay-max-sessions 1

# 导出 64 位十六进制共享密钥 PSK（磁盘上为 32 字节原始二进制，请勿直接 cat）
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 步骤 2B：其他架构（如 ARM64）从源码编译部署

```bash
sudo apt-get update && sudo apt-get install -y git build-essential cmake ninja-build pkg-config libssl-dev python3
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote
sudo ./scripts/deploy_signal_server.sh --from-source --public-ip <YOUR_SERVER_PUBLIC_IP>
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 步骤 3：验证、升级与卸载

```bash
sudo systemctl status lanremote-signal.service --no-pager
sudo ss -ulnp | grep -E '17891|17892'
sudo journalctl -u lanremote-signal.service -n 50 --no-pager

# 后续直接从 GitHub 拉取升级（保留已有密钥、地址和中继配置）
sudo ./deploy_signal_server.sh

# 完全卸载
sudo systemctl disable --now lanremote-signal.service
sudo rm -f /etc/systemd/system/lanremote-signal.service /usr/local/bin/lanremote-signal
sudo systemctl daemon-reload
# sudo rm -rf /etc/lanremote
```

---

## 四、无 GUI 环境构建与测试（CLI / CI）

配置 `LANREMOTE_BUILD_GUI=OFF` 仅构建核心库、CLI（`--version` / `--discover` / `--wan-id` / `--wan-probe` / `--ssh-proxy` / `--headless-host --ssh-only`）和单元测试，无需 Qt：

```bash
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLANREMOTE_BUILD_GUI=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-headless -j4
ctest --test-dir build-headless --output-on-failure
```

---

## 五、首次连接、公网联调与常用排障

### 1. 局域网首次连接
1. 在被控端（Host）启动 LanRemote，开启 Host 服务并完成屏幕录制与输入授权，主窗口会显示本机 IP、端口（默认 `17890`）和 6 位临时 PIN。
2. 在主控端（Viewer）选择局域网发现列表中的 Host（禁用 mDNS 时直接输入 `IP:17890`）。
3. 首次连接时两端核对**完整 SHA-256 证书指纹（TOFU）**并输入 6 位 PIN，确认后勾选记住设备，后续免重输指纹。

### 2. 公网 P2P 首次配对与自检
1. 在两端主窗口「公网信令设置」中填入 `<YOUR_SERVER_PUBLIC_IP>` 与 64 位十六进制 PSK，并开启公网模式。
2. **推荐先在局域网配对信任**（或通过 `--trust-add` 交换设备名片）；离开局域网后输入被控端**公网短 ID**（`XXX-XXX-XXXX`）或**设备名片**（`lanremote://wan/...`）即可自动 P2P 直连。
3. 若首次就需跨公网配对陌生设备，可在被控端临时勾选「临时允许陌生设备凭 6 位 PIN 从公网连入」，配对信任后取消勾选。
4. **CLI 连通性探测**：
   ```bash
   lanremote --wan-id
   lanremote --wan-probe --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk --wan-bypass-tun 1
   ```

### 3. 代理网络拉取与配置目录
- 下载较慢时可附加临时代理环境变量：
  ```bash
  https_proxy=http://127.0.0.1:7897 curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
  chmod +x update_lanremote.sh
  https_proxy=http://127.0.0.1:7897 ./update_lanremote.sh
  ```
- 各平台敏感配置均以 `0600` 权限保存在本机：
  - macOS 客户端：`~/Library/Application Support/LanRemote/`
  - Ubuntu 客户端：`~/.config/lanremote/`
  - Linux 信令服务端：`/etc/lanremote/`

---

## 六、受信任 SSH / VS Code Remote-SSH 隧道配置

无需把 22 端口暴露到公网，直接复用 LanRemote 已加密的局域网 TLS 1.3 / 公网 QUIC P2P 与中继链路进行 SSH 登录与 **VS Code Remote-SSH** 开发：

1. **被控端（Host）**：确保本机 `sshd` 监听 `127.0.0.1:22`，在图形界面开启 SSH 隧道，或在无桌面服务器上启动纯 SSH 模式：
   ```bash
   lanremote --headless-host --ssh-only --ssh-port 22 \
     --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk
   ```
2. **添加信任设备**（SSH 隧道仅允许已信任证书指纹连入）：
   ```bash
   # 在主控端查看本机设备名片
   lanremote --wan-id
   # 在被控端将其加入信任列表
   lanremote --trust-add "lanremote://wan/..." --name "my-macbook"
   ```
3. **主控端连接**：可在 LanRemote 主界面一键写入 `~/.ssh/config`，或手动添加：
   ```sshconfig
   Host ubuntu-dev
     HostName lanremote-ubuntu-dev
     User your-linux-user
     ProxyCommand "/Applications/LanRemote.app/Contents/MacOS/lanremote" --ssh-proxy --device XXX-XXX-XXXX --mode auto
   ```
   配置完成后直接 `ssh ubuntu-dev` 或在 **VS Code Remote-SSH** 中选择 `ubuntu-dev` 即可。
