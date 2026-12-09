# 信令服务器中继配置

Linux systemd 部署的中继流量共享总预算，软件包默认上限为 **24 Mbps**，最多 **4 路**。局域网和公网 P2P 直连的视频流量不经过中继。

| 参数 | 取值 | 默认值 |
| --- | --- | --- |
| `--relay-kbps` | `0` 至 `1000000` kbps，设为 `0` 禁用中继 | `24000` |
| `--relay-max-sessions` | `1` 至 `16` 路 | `4` |

服务器峰值带宽约 200 Mbps 且可持续负载充足时，可先采用 24～30 Mbps。3～5 Mbps 的服务器可先采用 2～3.5 Mbps，并将并发限制为 1 路。给信令、其他服务和流量突发保留余量。

首次部署需提供服务器地址。示例使用事先设置的环境变量传入地址。

```bash
sudo ./deploy_signal_server.sh --public-ip "$SERVER_PUBLIC_IP" \
  --relay-kbps 30000 --relay-max-sessions 4
```

部署脚本将显式配置保存至服务器本机 `/etc/lanremote/deploy.conf`（0600），并在 `/etc/systemd/system/lanremote-signal.service.d/override.conf` 中覆盖启动命令。后续升级省略参数可沿用保存值，传入某项参数仅更新对应值。

```bash
sudo ./deploy_signal_server.sh --relay-kbps 3000 --relay-max-sessions 1
sudo ./deploy_signal_server.sh
```

可通过 `systemctl cat lanremote-signal.service` 核对最终配置。Viewer 的工具栏码率限制单条视频流，中继服务器的限速则由所有中继会话共享。
