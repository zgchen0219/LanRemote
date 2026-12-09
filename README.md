# LanRemote

LanRemote 是面向局域网及公网 P2P 日常办公的跨平台远程桌面应用。同一个程序可以当被控端（Host），也可以当主控端（Viewer）。支持 macOS 12.3+（Apple Silicon / Intel）和 Ubuntu 22.04 / 24.04（X11 或 Wayland）。分发包的实际 macOS 最低版本还取决于打包时使用的 Qt、FFmpeg 和其他动态库。

- H.264 硬件编码优先。画面静止时补发清晰帧，再降低编码频率，便于阅读代码和文档。
- 支持 macOS ↔ Ubuntu 的 Cmd/Ctrl 办公快捷键互通、像素滚轮、多显示器、双向文本与 PNG 剪贴板，以及双向无缝文件拖拽和跨机文件复制粘贴。
- 连接使用 TLS 1.3。首次连接在可信场合核对完整 SHA-256 证书指纹（TOFU），再使用 Host 显示的六位 PIN 配对。可选择记住已核对的设备。

## 连接与使用

1. 在 Host 上启动 LanRemote，启用 Host 服务，完成当前桌面需要的屏幕录制与输入控制授权。主窗口会显示 IP、端口和临时 PIN。
2. 在 Viewer 的局域网设备列表选择 Host，输入 PIN。如果网络禁用了 mDNS，在直连栏输入 Host 的 IP 和端口。
3. 首次连接时与 Host 核对完整证书指纹，再确认连接。在远程窗口可切换显示器、画质、快捷键互通、滚轮方向和剪贴板同步。可将本地文件拖进远程窗口。默认接收目录为 `~/Downloads/LanRemote/`。

命令行用法（以下以 CMake GUI 构建为例）：

```bash
./build/lanremote
./build/lanremote --version
./build/lanremote --discover
./build/lanremote --wan-id
./build/lanremote --headless-host --pin <HOST_PIN> --port 17890 \
  [--signal-server <SIGNAL_HOST>] [--signal-psk-file /path/to/signal.psk] \
  [--wan-allow-pin] [--wan-bypass-tun 1]
./build/lanremote --wan-probe --signal-server <SIGNAL_HOST> --signal-psk-file /path/to/signal.psk \
  [--wan-id <SHORT_ID_OR_CARD>] [--wan-bypass-tun 1]
```

将 `<HOST_PIN>` 与 `<SIGNAL_HOST>` 替换为实际配置。`--discover` 扫描约三秒；`--wan-id` 打印本机公网短 ID 与含完整 SHA-256 指纹的设备名片；`--headless-host` 使用 GUI 构建中的本机平台后端但不创建主窗口（可选接入公网信令待机，默认仅允许已信任设备公网接入，需显式 `--wan-allow-pin` 才临时开放公网 6 位 PIN）。Wayland 仍需在已登录的桌面中通过系统 Portal 授权。配置 `LANREMOTE_BUILD_GUI=OFF` 可以只构建核心库、支持 `--version` / `--discover` / `--wan-id` / `--wan-probe` 的 CLI 和单测，适合无图形环境的 CI。

### 双向无缝文件拖拽与跨机文件复制粘贴

- **主控 → 被控**。开启远程窗口工具栏的「无缝拖放」，将本机常规文件拖到远程画面中的目标界面，再松开。画面高亮时将按落点投递。拖到黑边、工具栏或状态栏，关闭开关，使用「发送文件」，或目标拒绝投递时，文件保存到被控端的 `~/Downloads/LanRemote/`（或已配置的目录）。
- **被控 → 主控**。在远程画面中按住左键拖起常规文件，向画面外拖动并越过视频控件边界。只有被控端确认当前是文件拖拽才接力。接力后可松手到本地 Finder、文件管理器或接受相应文件拖拽类型的应用。macOS 主控使用 AppKit 文件承诺，小批次预拉取，大批次由目标请求时传输。Linux 主控先拉取再开始本地拖放，拉取完成时若已松手，则保存到主控端的默认接收目录。
- **平台能力**。macOS 被控端支持 AppKit 定向投递和常规文件反向捕获。X11 被控端使用 XDND，取决于源或目标窗口是否支持文件 URI。Wayland 被控端仅支持可关闭的正向自动粘贴兜底，反向取文件请用跨机复制粘贴。目录与符号链接不参与无缝拖放。
- **跨机文件复制粘贴**。在任一端的文件管理器复制本地常规文件，保持两端的剪贴板同步开启。在接收端看到文件可粘贴后，使用系统粘贴快捷键。合计不超过 50 MiB 的文件会自动拉取到本机暂存目录。较大的文件可使用拖拽或「发送文件」。

### 公网 P2P 模式、自建信令与代理直绑绕过

1. **连接仲裁与安全模型（选项 A 默认）**：
   - 在连接框输入局域网 `IP:端口`、公网短 ID（`XXX-XXX-XXXX`）或复制的设备名片（`lanremote://wan/...`）时，内部统一由 `ConnectionArbiter` 竞速：同局域网自动 200ms 优先命中 `LAN-TLS`（零公网信令流量），跨网自动切换为基于 `picoquic + picotls` 的端到端加密 `WAN-IPv6` / `WAN-IPv4` P2P 直连。
   - 默认勾选「仅允许已信任设备公网连入」（选项 A）；如需从公网临时首次配对陌生设备，可手动勾选「临时允许陌生设备凭 6 位 PIN 从公网连入」。公网配置与 64 位十六进制 PSK 仅以 `0600` 权限原子保存在用户配置目录的 `wan_config.json` 中，绝不写入日志。
   - 公网视频流启用迟滞 ABR（`8000 kbps` 起步、`1500 ~ 14000 kbps`、运行期调码率防 IDR 风暴、1.25x VBV、900ms 静止刷新）与 30 秒内短断线自动重连（保持 Wayland Portal 授权会话不销毁）。
2. **自建轻量化信令服务器（零视频中继，仓库不含任何私密公网 IP）**：
   - 信令服务端位于 `server/`，仅负责 UDP `17891`（注册/撮合）与 `17892`（NAT 类型与端口步长探测），不转发任何音视频或文件流量，常驻内存 `< 2 MB`。
   - **首次部署必须由运维者在目标机输入服务器公网 IP**（配置仅以 `0600` 保存在目标机 `/etc/lanremote/`，绝不提交到 Git），无需克隆仓库，直接从 GitHub Release 拉取脚本安装/升级：
     ```bash
     # 1. 信令服务端首次部署（Linux x86_64 + systemd，自动生成 0600 PSK 并启用 16MB/5% CPU 硬隔离服务）
     curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
     chmod +x deploy_signal_server.sh
     sudo ./deploy_signal_server.sh --public-ip <YOUR_SERVER_PUBLIC_IP>
     # 服务端后续升级（自动保留已有 PSK 与配置）
     sudo ./deploy_signal_server.sh

     # 2. 客户端首次安装（macOS 15+ Apple Silicon / Ubuntu 22.04 & 24.04 x86_64，按提示输入服务器公网 IP 与 PSK）
     curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
     chmod +x update_lanremote.sh
     ./update_lanremote.sh
     # 客户端后续升级（自动保留本机 wan_config.json 与已信任设备）
     ./update_lanremote.sh
     ```
   - 服务器安全组 / 防火墙放行入方向 UDP `17891` 与 `17892` 即可。
3. **单 Socket 直绑物理网卡绕过代理 TUN（零系统路由修改）**：
   - 默认开启「公网直绑物理网卡绕过代理 TUN」（CLI 参数 `--wan-bypass-tun`）：在 macOS 上通过 `IP_BOUND_IF` / `IPV6_BOUND_IF`，在 Ubuntu Linux ≥ 5.7 上通过 `SO_BINDTODEVICE`（无需 root），仅将 LanRemote 自身公网 UDP Socket 绑定至活跃物理网卡（排除 `utun` / `Meta` / `docker` / `198.18.0.0/15`）。
   - 用户本机代理（如 Clash Verge 全局 + 虚拟网卡 TUN）无需关闭或修改全局路由表，也不影响其他进程；当信令地址为 IP 字面量时直接解析，不触发系统 DNS 查询；直绑失败时自动安全回退为普通 Socket。

### 局域网防火墙

Host 默认使用 TCP `17890` 建立 Control、Media 和 Bulk TLS 连接。放行局域网访问该 TCP 端口，使用自定义 Host 端口时按实际值放行。自动发现需要局域网 UDP `5353` mDNS 组播，禁用组播时可用 IP 直连。Ubuntu 使用 UFW 时，以 `192.168.1.0/24` 为例：

```bash
sudo ufw allow from 192.168.1.0/24 to any port 17890 proto tcp
sudo ufw allow from 192.168.1.0/24 to any port 5353 proto udp
```

将示例网段改为实际可信局域网。macOS 使用系统防火墙时，请在「系统设置 → 网络 → 防火墙 → 选项」允许打包后的 LanRemote.app 接收传入连接。

## macOS 构建和打包

安装 Xcode Command Line Tools、Homebrew 及构建工具。使用 Qt 6：

```bash
xcode-select --install
brew install cmake ninja pkg-config qt ffmpeg openssl@3 spdlog nlohmann-json python
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLANREMOTE_BUILD_GUI=ON -DLANREMOTE_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/lanremote
```

Host 需要在「系统设置 → 隐私与安全性」授予 LanRemote **屏幕录制**及**辅助功能**权限。不同 macOS 版本中屏幕录制可能显示为「屏幕与系统音频录制」。系统要求重启应用时，退出后重新打开。权限与实际启动的程序标识相关，从源代码运行和使用打包应用时可能需要分别授权。

从项目根目录生成 Release 应用与磁盘映像：

```bash
packaging/macos/package_macos.sh
```

脚本生成 `dist/LanRemote.app` 和 `dist/LanRemote-<版本>-macos-<架构>.dmg`，包含 Qt 框架、Cocoa 插件和所需动态库，并进行临时本地签名。挂载 DMG 后可以将 LanRemote 拖入其中的 Applications 链接。本地签名供开发测试，外部分发需使用适当的 Developer ID 签名及公证流程。

默认打包目标为 macOS 12.3。为覆盖该版本，所选 Qt 和其他动态库也须支持 12.3。如果本机 Homebrew 库只支持较新的系统，可显式对齐本机构建。例如在针对 macOS 27.0 构建的依赖环境：

```bash
LANREMOTE_MACOS_DEPLOYMENT_TARGET=27.0 packaging/macos/package_macos.sh
```

```bash
codesign --verify --deep --strict dist/LanRemote.app
plutil -lint dist/LanRemote.app/Contents/Info.plist
dist/LanRemote.app/Contents/MacOS/lanremote --version
```

## Ubuntu 22.04 / 24.04 构建和打包

在目标 Ubuntu 版本中构建，以使用与安装环境一致的 Qt、FFmpeg 和系统库 ABI。Qt 6 等开发包可能需要启用 `universe`。以下命令与 `packaging/linux/build_ubuntu.sh --deps` 输出的依赖清单一致。

```bash
sudo apt update
sudo apt install build-essential cmake ninja-build pkg-config python3-venv ca-certificates \
  qt6-base-dev libqt6opengl6-dev qt6-qpa-plugins qt6-wayland libgl1-mesa-dev \
  libavcodec-dev libavutil-dev libswscale-dev libssl-dev libspdlog-dev nlohmann-json3-dev \
  libasio-dev libgtest-dev libx11-dev libxext-dev libxdamage-dev libxfixes-dev libxtst-dev libxrandr-dev \
  libpipewire-0.3-dev libdbus-1-dev libva-dev libdrm-dev pipewire xdg-desktop-portal dpkg-dev desktop-file-utils
```

Ubuntu 24.04 及更新版本还需要安装 `libei-dev`，以启用 Wayland 的 EIS 输入通道。也可以让脚本安装这些依赖并执行 Release 构建和测试。

```bash
packaging/linux/build_ubuntu.sh --install-deps
```

依赖已安装时，执行 `packaging/linux/build_ubuntu.sh` 即可构建和测试。项目要求 CMake 3.24+。如果系统 CMake 太旧，脚本会在 `build-ubuntu/cmake-venv` 中安装固定版本的 CMake。`LANREMOTE_CMAKE` 可指定已有的 CMake 可执行文件。Ubuntu 22.04 的基础归档使用 CMake 3.22。 [Ubuntu 22.04 CMake 包](https://packages.ubuntu.com/jammy/cmake)

默认产物为 `build-ubuntu/lanremote`。在同一 Ubuntu 环境打包并安装：

```bash
packaging/linux/package_deb.sh
sudo apt install "./dist/lanremote_0.3.0_$(dpkg --print-architecture).deb"
lanremote
```

DEB 安装应用、桌面入口及图标。共享库依赖由 `dpkg-shlibdeps` 根据目标系统解析，并补充 Qt 平台插件、PipeWire 与 Portal 运行环境。包名中的版本会随 CMake 项目版本变化。 [Ubuntu dpkg-shlibdeps 手册](https://manpages.ubuntu.com/manpages/jammy/man1/dpkg-shlibdeps.1.html)

### X11 与 Wayland

- **X11**直接在已登录的 X11 桌面运行，依赖 XShm、XDamage、XTest 和 RandR。需要当前桌面的 `DISPLAY` 与有效的 Xauthority。
- **Wayland**使用桌面 Portal 的 RemoteDesktop / ScreenCast 合并会话及 PipeWire。支持 EIS 的 Portal 通过其授权的 EIS 通道处理远程键鼠输入。在 Host 顶部点击「授权屏幕录制与远程控制」，在系统弹窗中批准控制并选择显示器。使用系统提供的 Portal 后端，例如 GNOME 的 `xdg-desktop-portal-gnome` 或 KDE 的 `xdg-desktop-portal-kde`。不具备远程桌面能力的 Portal 后端仅能提供它所支持的权限。
- Portal 支持持久授权并返回令牌时，LanRemote 将其原子保存到 `~/.config/lanremote/wayland_portal.json`，文件权限为 `0600`。再次授权会尝试恢复。令牌失效时可以重新授权。旧版 Portal 或桌面后端可能每次显示授权弹窗，最终由桌面决定。 [RemoteDesktop 会话持久化规范](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.RemoteDesktop.html#session-persistence)
- Linux 默认使用 `XDG_SESSION_TYPE` 选择后端，缺省时优先使用 `WAYLAND_DISPLAY`，再使用 `DISPLAY`。Ubuntu GUI 默认包含两种本机后端。仅构建 X11 时可传入 `-DLANREMOTE_ENABLE_WAYLAND=OFF`。

## 无 GUI 构建与测试

```bash
cmake -S . -B build-headless -G Ninja -DCMAKE_BUILD_TYPE=Debug -DLANREMOTE_BUILD_GUI=OFF -DLANREMOTE_BUILD_TESTS=ON
cmake --build build-headless
ctest --test-dir build-headless --output-on-failure
```
