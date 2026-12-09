# LanRemote

LanRemote 是面向局域网及公网的跨平台远程桌面应用。同一个程序既可作为被控端（Host），也可作为主控端（Viewer），支持 **macOS 12.3+（Apple Silicon / Intel）** 和 **Ubuntu 22.04 / 24.04（X11 & Wayland）**，并提供轻量级自建公网信令与加密中继兜底服务端（Linux systemd，常驻 `< 2 MB`，优先局域网与 P2P 直连，仅当双端对称 NAT 无法打洞时自动降级为复用 UDP 17891 的端到端加密中继）。

- **低延迟办公画质**：H.264 硬件编码优先；画面静止时补发清晰帧再降频，适合阅读代码和文档；公网模式内置迟滞 ABR 与 30 秒短断线自动重连。
- **高效办公互通**：macOS ↔ Ubuntu 的 Cmd/Ctrl 快捷键互通、像素滚轮、多显示器、双向文本/PNG 剪贴板，以及**双向无缝文件拖拽与跨机文件复制粘贴**。
- **端到端安全**：局域网使用 TLS 1.3，公网直连与中继兜底均使用 `picoquic + picotls` 端到端加密（中继服务端仅透传密文、不解密任何画面或文件）；首次连接核对完整 SHA-256 证书指纹（TOFU）+ 六位 PIN，公网默认仅允许已信任设备连入；支持单 Socket 直绑物理网卡绕过代理 TUN（零系统路由修改）。

---

## 目录

- [平台支持与部署方式总览](#平台支持与部署方式总览)
- [一、macOS 客户端完整部署](#一macos-客户端完整部署)
- [二、Ubuntu 22.04 / 24.04 客户端完整部署](#二ubuntu-2204--2404-客户端完整部署)
- [三、Linux 云服务器：自建公网信令服务端完整部署](#三linux-云服务器自建公网信令服务端完整部署)
- [四、无 GUI 环境构建与测试（CLI / CI）](#四无-gui-环境构建与测试cli--ci)
- [五、首次连接、公网联调与常用排障](#五首次连接公网联调与常用排障)
- [六、功能说明与命令行参考](#六功能说明与命令行参考)

---

## 平台支持与部署方式总览

| 目标平台 / 角色 | 推荐部署方式 | 备注 |
| --- | --- | --- |
| **macOS 15+（Apple Silicon M1–M4）** | GitHub Release 一键脚本（DMG） | 免克隆仓库、自动 SHA-256 校验与更新 |
| **macOS 12.3–14 或 Intel Mac** | 源码编译 + 本地打包 DMG | 按本机系统/依赖 ABI 本地构建 |
| **Ubuntu 24.04 / 22.04（x86_64，X11 & Wayland）** | GitHub Release 一键脚本（DEB） | 自动解析依赖并安装桌面入口 |
| **其他 Linux（ARM64 / Debian / 其他 Ubuntu 版本）** | 源码编译 + 打包安装 | 兼容 X11 与 Wayland（可按需关闭 Wayland） |
| **公网信令服务端（Linux x86_64 + systemd）** | GitHub Release 一键部署脚本 | 静态链接 OpenSSL（仅依赖 glibc 2.35+），`24MB / 20% CPU` 硬隔离，内置加密中继兜底 |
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
./update_lanremote.sh --version v0.3.0
```

安装完成后验证与启动：

```bash
# 3. 校验已安装版本
/Applications/LanRemote.app/Contents/MacOS/lanremote --version

# 4. 启动应用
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
# 默认部署目标为 macOS 12.3；若本机 Homebrew 依赖仅支持当前系统版本，可显式对齐，例如：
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

无需 `git clone`，在 Ubuntu 桌面终端执行：

```bash
# 1. 确保具备基础下载工具
sudo apt-get update && sudo apt-get install -y curl ca-certificates

# 2. 下载一键安装/更新脚本并赋权
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh

# 3. 首次安装（自动识别 Ubuntu 22.04/24.04，下载 DEB、校验 SHA-256、安装依赖并引导配置公网信令）
./update_lanremote.sh
```

可选参数（按需使用）：

```bash
# 仅局域网使用（跳过首次公网信令交互配置）
./update_lanremote.sh --skip-wan-setup

# 首次安装时直接通过参数写入公网信令配置（仅以 0600 保存在本机）
./update_lanremote.sh --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk <64位十六进制PSK>
```

局域网防火墙放行（如本机启用了 UFW，以 `192.168.1.0/24` 为例，请替换为实际可信局域网网段）：

```bash
# 4. 放行局域网主连接端口（TCP 17890）与 mDNS 自动发现（UDP 5353）
sudo ufw allow from 192.168.1.0/24 to any port 17890 proto tcp
sudo ufw allow from 192.168.1.0/24 to any port 5353 proto udp
```

验证与启动：

```bash
# 5. 验证安装版本
lanremote --version

# 6. 启动应用（也可直接从系统应用菜单打开 LanRemote）
lanremote &
```

**X11 与 Wayland 使用提示：**
- **Wayland 桌面**（Ubuntu 默认 GNOME）：在主窗口点击「授权屏幕录制与远程控制」，在系统弹窗中允许远程控制并选择显示器。系统支持持久授权时会自动以 `0600` 权限保存令牌到 `~/.config/lanremote/wayland_portal.json`。
- **X11 桌面**：需在已登录的 X11 会话中运行，具备有效的 `DISPLAY` 与 Xauthority。

**后续升级与卸载：**

```bash
# 后续直接拉取最新版（自动保留 ~/.config/lanremote/ 中的公网配置、Portal 令牌与信任列表）
./update_lanremote.sh

# 卸载应用（如需同时清理配置，再删除 ~/.config/lanremote）
sudo apt-get remove -y lanremote
# rm -rf "$HOME/.config/lanremote"
```

---

### 方式 B：从源码构建、打包 DEB 并安装（ARM64 / 其他版本 / 开发者）

在目标 Linux 发行版上直接构建，以匹配本机 Qt、FFmpeg 和系统库 ABI：

```bash
# 1. 克隆仓库
sudo apt-get update && sudo apt-get install -y git ca-certificates
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote

# 2. 自动安装全部编译与运行依赖，并执行 Release 构建 + 全量单测
# （Ubuntu 22.04 系统 CMake 3.22 低于 3.24 时，脚本会自动在 build-ubuntu/cmake-venv 安装固定版本 CMake）
packaging/linux/build_ubuntu.sh --install-deps

# 3. 打包成 .deb 并安装
packaging/linux/package_deb.sh
sudo apt-get install -y --reinstall "./dist/lanremote_$(build-ubuntu/lanremote --version | awk '{print $2}')_$(dpkg --print-architecture).deb"

# 4. 启动应用
lanremote &
```

如需**手动安装依赖**（与 `packaging/linux/build_ubuntu.sh --deps` 一致，部分系统需先启用 `universe` 仓库）：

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

## 三、Linux 云服务器：自建公网信令与加密中继服务端完整部署

服务端 `lanremote-signal` 负责节点注册、撮合与 NAT 探测；**局域网与 P2P 直连成功时 0 流量经过服务器**，仅当双端对称 NAT 或严苛防火墙导致 P2P 打洞失败时，才自动在**同一个 UDP `17891` 端口**启用端到端 QUIC 加密中继兜底（服务器看不到任何明文内容）。服务由 systemd 隔离为 `MemoryMax=24M / CPUQuota=30% / Nice=19`，默认总中继限速 `24 Mbps`、最多 `4` 路并发。部署脚本接受 `--relay-kbps` 与 `--relay-max-sessions`，并在后续更新时保留自定义值。设为 `--relay-kbps 0` 可关闭中继，部署脚本不会修改系统 UFW 或干扰同机其他业务。

服务器峰值带宽约 200 Mbps 且可持续负载充足时，可从 `24000` 到 `30000` kbps 起步。带宽为 3～5 Mbps 时，可从 `2000` 到 `3500` kbps 起步，并考虑将中继并发限制为 1 路。限速是所有中继会话共享的总预算。[中继部署与升级说明](docs/DEPLOY_GUIDE.md)

### 步骤 1：放行服务器安全组 / 防火墙端口

在云厂商控制台安全组中放行 **入方向 UDP `17891` 与 `17892`**；如果服务器开启了本机防火墙，请同步放行：

```bash
# Ubuntu / Debian (UFW)
sudo ufw allow 17891/udp comment 'LanRemote signal primary'
sudo ufw allow 17892/udp comment 'LanRemote signal aux'

# CentOS / Rocky / AlmaLinux (firewalld)
# sudo firewall-cmd --permanent --add-port=17891/udp --add-port=17892/udp
# sudo firewall-cmd --reload
```

### 步骤 2A：GitHub Release 一键部署（推荐，Linux x86_64 + systemd）

兼容 Ubuntu 22.04+、Debian 12+ 等 glibc 2.35+ 发行版，无需克隆仓库：

```bash
# 1. 下载服务端部署脚本并赋权
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
chmod +x deploy_signal_server.sh

# 2. 首次部署（必须输入当前服务器的公网 IP，仅以 0600 保存在本机 /etc/lanremote/deploy.conf）
sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP"
# 按服务器带宽覆盖中继配置时，可加 --relay-kbps 30000 --relay-max-sessions 4

# 3. 导出 64 位十六进制共享密钥 PSK（文件本身为 32 字节原始二进制，请勿直接 cat）
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 步骤 2B：其他架构（如 ARM64）从源码编译部署

```bash
# 1. 安装基础编译工具
sudo apt-get update && sudo apt-get install -y git build-essential cmake ninja-build pkg-config libssl-dev python3

# 2. 克隆仓库并低优先级单核编译安装（不影响同机已有服务）
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote
sudo ./scripts/deploy_signal_server.sh --from-source --public-ip <YOUR_SERVER_PUBLIC_IP>

# 3. 导出生成的 64 位十六进制共享密钥 PSK
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 步骤 3：验证、升级与卸载

```bash
# 检查服务状态、内存占用与 UDP 端口监听
sudo systemctl status lanremote-signal.service --no-pager
sudo ss -ulnp | grep -E '17891|17892'
sudo journalctl -u lanremote-signal.service -n 50 --no-pager

# 后续直接从 GitHub 拉取升级（保留已有密钥、地址和中继配置）
sudo ./deploy_signal_server.sh

# 完全卸载服务端（如需删除密钥与配置，再执行 rm -rf /etc/lanremote）
sudo systemctl disable --now lanremote-signal.service
sudo rm -f /etc/systemd/system/lanremote-signal.service /usr/local/bin/lanremote-signal
sudo systemctl daemon-reload
# sudo rm -rf /etc/lanremote
```

---

## 四、无 GUI 环境构建与测试（CLI / CI）

配置 `LANREMOTE_BUILD_GUI=OFF` 仅构建核心库、CLI（`--version` / `--discover` / `--wan-id` / `--wan-probe`）和单元测试，无需 Qt 图形环境：

```bash
git clone https://github.com/zgchen0219/LanRemote.git
cd LanRemote
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLANREMOTE_BUILD_GUI=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-headless -j4
ctest --test-dir build-headless --output-on-failure
```

---

## 五、首次连接、公网联调与常用排障

### 1. 局域网首次连接
1. 在被控端（Host）启动 LanRemote，开启 Host 服务并完成屏幕录制与输入授权，主窗口会显示本机 IP、端口（默认 `17890`）和 6 位临时 PIN。
2. 在主控端（Viewer）选择局域网发现列表中的 Host（禁用 mDNS 时直接输入 `IP:17890`）。
3. 首次连接时两端核对**完整 SHA-256 证书指纹（TOFU）**并输入 6 位 PIN，确认后建议勾选记住设备，后续免重输指纹。

### 2. 公网 P2P 首次配对与自检
1. **填写公网信令**：若安装脚本阶段跳过了配置，可在两端主窗口「公网信令设置」中填入 `<YOUR_SERVER_PUBLIC_IP>` 与服务端导出的 64 位十六进制 PSK（在服务端执行 `sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo`），并开启公网模式。
2. **安全配对（默认选项 A）**：
   - 推荐先在局域网配对并信任设备；之后离开局域网，在主控端输入被控端主窗口显示的**公网短 ID**（`XXX-XXX-XXXX`）或**设备名片**（`lanremote://wan/...`）即可自动 P2P 直连。
   - 若首次就需跨公网配对陌生设备，可在被控端临时勾选「临时允许陌生设备凭 6 位 PIN 从公网连入」，配对并信任后再取消勾选。
3. **CLI 连通性探测**（排查 NAT / 信令连通性）：
   ```bash
   # macOS 路径为 /Applications/LanRemote.app/Contents/MacOS/lanremote，Ubuntu 为 lanremote
   lanremote --wan-id
   lanremote --wan-probe --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk --wan-bypass-tun 1
   ```

### 3. 代理网络拉取与排障
- **新机器直连 GitHub 较慢或超时**：可在下载与安装命令前临时附加代理环境变量：
  ```bash
  https_proxy=http://127.0.0.1:7897 curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
  chmod +x update_lanremote.sh
  https_proxy=http://127.0.0.1:7897 ./update_lanremote.sh
  ```
- **私有 Fork 或遇到 GitHub API 限流**：可先执行 `gh auth login`，或通过 `GITHUB_TOKEN=<只读Token> ./update_lanremote.sh` 拉取。
- **各平台配置目录一览**（敏感文件均自动使用 `0600` 权限，绝不入库）：
  - macOS 客户端：`~/Library/Application Support/LanRemote/`（含 `wan_config.json`、证书与信任列表）
  - Ubuntu 客户端：`~/.config/lanremote/`（含 `wan_config.json`、`wayland_portal.json`、证书与信任列表）
  - Linux 信令服务端：`/etc/lanremote/`（含 `deploy.conf`、`signal.psk`）

---

## 六、功能说明与命令行参考

### 命令行用法

```bash
lanremote
lanremote --version
lanremote --discover
lanremote --wan-id
lanremote --headless-host --pin <HOST_PIN> --port 17890 \
  [--signal-server <YOUR_SERVER_PUBLIC_IP>] [--signal-psk-file /path/to/signal.psk] \
  [--wan-allow-pin] [--wan-bypass-tun 1]
lanremote --wan-probe --signal-server <YOUR_SERVER_PUBLIC_IP> --signal-psk-file /path/to/signal.psk \
  [--wan-id <SHORT_ID_OR_CARD>] [--wan-bypass-tun 1]
```

- `--discover`：局域网 mDNS 扫描约 3 秒。
- `--wan-id`：打印本机公网短 ID 与包含完整 SHA-256 指纹的设备名片。
- `--headless-host`：使用 GUI 构建中的本机平台后端但不创建主窗口（可选接入公网信令待机，默认仅允许已信任设备公网接入，需显式 `--wan-allow-pin` 才临时开放公网 6 位 PIN）。Wayland 仍需在已登录桌面中通过系统 Portal 授权。

### 双向无缝文件拖拽与跨机文件复制粘贴

- **主控 → 被控**：开启远程窗口工具栏的「无缝拖放」，将本机常规文件拖到远程画面中的目标界面再松开。画面高亮时按落点投递；拖到黑边/工具栏/状态栏、关闭开关、使用「发送文件」或目标拒绝投递时，自动保存到被控端 `~/Downloads/LanRemote/`（或已配置的目录）。
- **被控 → 主控**：在远程画面中按住左键拖起常规文件，向画面外拖动并越过视频控件边界。仅在被控端确认当前为文件拖拽时才接力。macOS 主控使用 AppKit 文件承诺（小批次预拉取、大批次按需拉取）；Linux 主控拉取后接力到 `QDrag`，拉取完成时若已松手则保存到主控端默认接收目录。
- **平台能力**：macOS 被控端支持 AppKit 定向投递与反向捕获；X11 被控端使用 XDND（取决于目标窗口是否支持文件 URI）；Wayland 被控端支持可关闭的正向自动粘贴兜底，反向取文件请使用跨机复制粘贴。目录与符号链接不参与无缝拖放。
- **跨机文件复制粘贴**：在任一端文件管理器复制常规文件且两端开启剪贴板同步时，合计不超过 50 MiB 的文件会自动拉取到本机暂存目录，接收端可直接使用系统粘贴快捷键粘贴；更大文件请使用拖拽或「发送文件」。

### 公网 P2P、仲裁与代理 TUN 直绑绕过

- **连接仲裁（`ConnectionArbiter`）**：在连接框输入局域网 `IP:端口`、公网短 ID（`XXX-XXX-XXXX`）或设备名片（`lanremote://wan/...`）时，同局域网 200ms 优先命中 `LAN-TLS`（零公网信令流量），跨网自动切换为 `picoquic + picotls` 端到端加密的 `WAN-IPv6` / `WAN-IPv4` P2P 直连。
- **公网自适应码率与断线重连**：公网视频流启用迟滞 ABR。直连从 `10000 kbps` 起步，中继从 `6000 kbps` 起步，均受工具栏码率上限约束；清晰办公模式在弱网下优先降帧率以保留分辨率，并支持 30 秒内短断线自动重连（保持 Wayland Portal 授权会话不销毁）。
- **单 Socket 直绑物理网卡绕过代理 TUN（默认开启，`--wan-bypass-tun`）**：在 macOS 上通过 `IP_BOUND_IF` / `IPV6_BOUND_IF`，在 Ubuntu Linux ≥ 5.7 上通过 `SO_BINDTODEVICE`（无需 root），仅将 LanRemote 自身公网 UDP Socket 绑定至活跃物理网卡（自动排除 `utun` / `Meta` / `docker` / `198.18.0.0/15`）。本机代理（如 Clash Verge 全局 + TUN）无需关闭或修改路由表，也不影响其他进程；当信令地址为 IP 字面量时不触发系统 DNS 查询，直绑失败时自动安全回退为普通 Socket。

### X11 与 Wayland 技术细节

- **X11**：依赖 XShm、XDamage、XTest 和 RandR，直接运行于已登录的 X11 桌面。
- **Wayland**：使用桌面 Portal 的 RemoteDesktop / ScreenCast 合并会话及 PipeWire；支持 EIS 的 Portal（如 Ubuntu 24.04 + `libei-dev`）通过 EIS 通道注入键鼠输入。需要系统提供具备远程桌面能力的 Portal 后端（如 `xdg-desktop-portal-gnome` 或 `xdg-desktop-portal-kde`）。
- Linux 默认依据 `XDG_SESSION_TYPE` 选择后端，缺省时优先 `WAYLAND_DISPLAY`，其次 `DISPLAY`。
