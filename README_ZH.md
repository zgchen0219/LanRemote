<div align="center">
  <img src="docs/assets/banner.svg" alt="LanRemote — 端到端加密的局域网与公网 P2P 远程桌面 + SSH 隧道" width="100%" />

  <p>
    <a href="README.md">English</a> · <strong>简体中文</strong> · <a href="docs/DEPLOYMENT_ZH.md">完整部署与排障指南</a> · <a href="docs/DEPLOY_GUIDE.md">中继限速说明</a> · <a href="https://github.com/zgchen0219/LanRemote/releases">下载 Release</a>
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

**LanRemote** 是一款使用 **C++20** 编写、专为 **macOS ↔ Ubuntu（Wayland & X11）** 办公与研发场景打造的端到端加密远程桌面与 SSH 隧道工具。同一个程序既可作为被控端（Host），也可作为主控端（Viewer）；优先局域网直连，跨网自动切换 **P2P QUIC** 或 **2 MB 盲转发密文中继**。

> **为什么名字里带 `Lan`？** 它最初为解决 Mac 与 Ubuntu 局域网无感低延迟互控而诞生，如今已演进为完整的 **局域网 + 公网 P2P/QUIC 远程桌面 + VS Code Remote-SSH 隧道**，同时保留了局域网级延迟和极简免运维的自建体验。

---

## 为什么选择 LanRemote？

- **2 MB 单二进制自建服务端 — 无需 Docker、Coturn 或数据库**  
  自建信令与中继服务 `lanremote-signal` 常驻内存 **`< 2 MB`**（systemd 硬隔离 `24 MB / 30% CPU`），云服务器仅需放行 **2 个 UDP 端口（`17891`、`17892`）**。局域网和公网 P2P 直连时服务器 **0 媒体流量**；双端对称 NAT 时自动复用 UDP `17891` 透传 `picoquic` 端到端密文，服务端看不到任何明文画面或文件。
- **开着 Clash / TUN 全局代理也能 P2P 直连（零路由修改）**  
  常规远控软件在开启 TUN 代理（如 Clash Verge、Mihomo）后极易导致 UDP 打洞失败。LanRemote 默认仅将**自身公网 UDP Socket** 直接绑定到活跃物理网卡（macOS `IP_BOUND_IF` / Linux ≥ 5.7 免 root `SO_BINDTODEVICE`），不改系统路由表、不影响其他任何软件。
- **内置受信任 SSH 与 VS Code Remote-SSH 隧道**  
  无需将 `22` 端口暴露到公网，直接复用 LanRemote 的 TLS 1.3 / QUIC P2P 与密文中继链路穿透 SSH（`--ssh-proxy` + `--headless-host --ssh-only`），支持 GUI 一键写入 `~/.ssh/config`，且严格限制仅已信任设备证书连入。
- **macOS Metal & Ubuntu Wayland 端到端零拷贝 60 FPS**  
  - **macOS**：ScreenCaptureKit → VideoToolbox H.264 → Metal 零拷贝渲染。  
  - **Ubuntu**：Wayland Portal 持久授权 + PipeWire + VAAPI DMA-BUF（`async_depth=1` 零排队）+ Ubuntu 24.04 `libei` EIS 输入（同时完整支持 X11）。  
  - **办公文字锐利优化**：画面静止时自动补发清晰 IDR 帧后再降频，搭配 VSync 帧步调器、迟滞 ABR 与 30 秒短断线无感重连（保留 Wayland Portal 会话不重弹窗）。
- **双向无缝原生文件拖拽 + 跨机图片/文件剪贴板**  
  直接将本地文件拖进远程窗口（支持目标窗口实时高亮落点），或**从远程画面按住文件直接拖出到本地桌面**（macOS AppKit 文件承诺 / X11 XDND / Wayland 自动粘贴兜底）。双向剪贴板同步支持纯文本、**PNG 截图** 以及 ≤ 50 MiB 文件跨机复制粘贴。
- **远程隐私黑屏模式 + 独立防死锁看门狗**  
  远控敏感内容时一键开启被控端黑屏、锁定本地键鼠并自动静音；由独立看门狗进程（`--privacy-watchdog`）监管，即使主进程异常崩溃或断连也能自动恢复 macOS/Linux KMS Gamma LUT 亮屏、输入和音频。

---

## 与主流开源远控对比

| 维度 | **LanRemote** | RustDesk | CrossDesk | Sunshine + Moonlight |
| :--- | :--- | :--- | :--- | :--- |
| **核心定位** | **macOS ↔ Ubuntu 研发/办公** | 全平台通用远控 | 全生态远控（Web/移动端/桌面墙） | 游戏串流 |
| **自建服务端成本** | **`< 2 MB` 单二进制，2 个 UDP 端口** | `hbbs` + `hbbr`（多 TCP/UDP 端口） | 服务端 + SQLite + Coturn + 端口池 | 非公网中继架构 |
| **中继隐私安全** | **纯 QUIC 密文盲转发** | 加密中继 | SRTP / TURN 中继 | 不适用 |
| **代理 TUN 兼容** | **内置单 Socket 直绑物理网卡** | 需手动配分流/路由 | 需手动配分流/路由 | 不适用 |
| **内置 SSH / VS Code 隧道** | **原生支持（`--ssh-proxy` / `--ssh-only`）** | 无 | 无 | 无 |
| **Wayland + PipeWire + EIS** | **原生 DMA-BUF + 持久 Portal** | 部分支持 | X11 + Portal | KMS / Wayland |
| **双向原生拖入/拖出文件** | **原生 AppKit / XDND + 目标高亮** | 独立文件管理窗口 | 双栏文件管理 + FUSE 剪贴板 | 无 |
| **隐私黑屏 + 崩溃看门狗** | **支持（独立子进程崩溃自动恢复）** | 视平台而定 | 支持（Win 虚拟屏） | 无 |
| **Windows / Web / 移动端 / 音频** | 暂未覆盖（聚焦 macOS + Ubuntu） | 支持 | 支持 | Moonlight 客户端 + 音频 |

---

## 系统架构

<div align="center">
  <img src="docs/assets/architecture.svg" alt="LanRemote 传输与零拷贝架构图" width="100%" />
</div>

1. **智能连接仲裁（`ConnectionArbiter`）**：输入局域网 `IP:端口`、公网短 ID（`XXX-XXX-XXXX`）或设备名片（`lanremote://wan/...`）时，同局域网 200ms 内优先命中 `LAN-TLS`（0 公网流量）；跨网自动走 `picoquic + picotls` 端到端加密 P2P 直连，对称 NAT 无法打洞时无缝降级到盲转发密文中继。
2. **零信任安全模型**：首次连接核对完整 **SHA-256 证书指纹（TOFU）** + 6 位 PIN；公网默认仅允许已信任设备接入（可临时勾选允许陌生设备凭 PIN 首次配对）；所有密钥与配置以 `0600` 权限仅存于本机。

---

## 60 秒快速上手

### 1. 安装桌面客户端（macOS 15+ Apple Silicon / Ubuntu 22.04 & 24.04 x86_64）

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/update_lanremote.sh
chmod +x update_lanremote.sh
./update_lanremote.sh
```

> 仅局域网使用可加 `--skip-wan-setup`。Intel Mac、macOS 12.3–14 及 Linux ARM64 源码编译请见 [完整部署与排障指南](docs/DEPLOYMENT_ZH.md)。

### 2. 可选：自建 2 MB 公网信令与加密中继服务端（Linux x86_64 + systemd）

在云服务器安全组放行入方向 **UDP `17891` 与 `17892`** 后执行：

```bash
curl -fsSLO https://github.com/zgchen0219/LanRemote/releases/latest/download/deploy_signal_server.sh
chmod +x deploy_signal_server.sh
sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP"

# 导出 64 位十六进制 PSK 填入两端客户端
sudo od -An -tx1 -v /etc/lanremote/signal.psk | tr -d ' \n'; echo
```

### 3. 通过内置隧道直连 OpenSSH / VS Code Remote-SSH（无需公网暴露 22 端口）

```bash
# 在 Ubuntu 被控端运行（支持无 GUI 的纯 SSH 模式）
lanremote --headless-host --ssh-only --ssh-port 22

# 在主控端通过 GUI 一键写入 ~/.ssh/config，或手动配置：
# Host ubuntu-dev
#   HostName lanremote-ubuntu-dev
#   User your-user
#   ProxyCommand "/Applications/LanRemote.app/Contents/MacOS/lanremote" --ssh-proxy --device XXX-XXX-XXXX --mode auto
ssh ubuntu-dev
```

---

## 常用命令行参考

```bash
lanremote                                  # 启动桌面端 GUI（同时支持 Host 与 Viewer）
lanremote --version                        # 查看版本
lanremote --discover                       # 局域网 mDNS 扫描（约 3 秒）
lanremote --wan-id                         # 打印公网短 ID 与含完整 SHA-256 指纹的设备名片

# 受信任 SSH 代理通道（供 OpenSSH / VS Code Remote-SSH 的 ProxyCommand 调用）
lanremote --ssh-proxy --device <目标设备> [--mode auto|lan|wan] [--timeout 15]

# 无窗口主机模式（桌面被控或无 GUI 纯 SSH 隧道被控）
lanremote --headless-host --pin <6位PIN> [--port 17890] [--ssh-tunnel 1] [--wan-bypass-tun 1]
lanremote --headless-host --ssh-only [--port 17890] [--ssh-port 22] \
  [--signal-server <IP>] [--signal-psk-file /path/to/signal.psk]

# 信任设备管理
lanremote --trust-add <指纹或设备名片> [--name <名称>]
lanremote --trust-list
lanremote --trust-remove <指纹或前缀>

# 公网 NAT 与信令连通性探测
lanremote --wan-probe --signal-server <IP> --signal-psk-file /path/to/signal.psk \
  [--wan-id <短ID或名片>] [--wan-bypass-tun 1] [--wan-wait 30]
```

---

## 详细文档

- [完整部署、源码编译、权限配置与排障指南（简体中文）](docs/DEPLOYMENT_ZH.md)
- [Deployment, Build & Troubleshooting Guide (English)](docs/DEPLOYMENT.md)
- [信令服务器中继限速与升级说明](docs/DEPLOY_GUIDE.md)

## 后续路线图

- [ ] H.265 (HEVC) 硬件编解码（进一步提升弱网/中继下的高分屏清晰度）
- [ ] 远端系统音频回传（基于 ScreenCaptureKit / PipeWire + Opus）
- [ ] 文件夹拖拽与大文件按需剪贴板拉取

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
