#!/usr/bin/env bash
set -euo pipefail

REPO="${LANREMOTE_REPO:-zgchen0219/LanRemote}"
TAG="latest"
PUBLIC_IP=""
FROM_SOURCE=0
VERIFY_SHA=1
CONF_DIR="/etc/lanremote"
CONF_FILE="$CONF_DIR/deploy.conf"
PSK_FILE="$CONF_DIR/signal.psk"
BIN_PATH="/usr/local/bin/lanremote-signal"
SERVICE_PATH="/etc/systemd/system/lanremote-signal.service"

usage() {
    cat <<EOF
LanRemote 信令服务器一键部署 / GitHub 拉取更新脚本（Linux x86_64 + systemd）

用法:
  sudo ./deploy_signal_server.sh [选项]

选项:
  --public-ip <IP>         首次部署必填：当前服务器的公网 IP（本机保存在 /etc/lanremote/deploy.conf，绝不入库）
  --version, -v <tag>      从 GitHub Release 拉取指定版本（默认 latest）
  --repo, -r <owner/name>  GitHub 仓库（默认 zgchen0219/LanRemote）
  --from-source            改用当前仓库 server/ 源码单核低优先级编译（默认直接拉取 GitHub 预编译二进制）
  --no-verify              跳过 SHA-256 校验

说明:
  - 首次部署必须提供 --public-ip 或在交互终端输入当前服务器公网 IP。
  - 后续更新直接执行 sudo ./deploy_signal_server.sh 即可从 GitHub 拉取新版二进制，
    自动保留已有 /etc/lanremote/signal.psk 与 /etc/lanremote/deploy.conf，不触碰 UFW 或其他服务。
  - 公开仓库免认证直接拉取；若触发 API 限流或使用私有 Fork，可先执行 gh auth login 或传入 GITHUB_TOKEN。
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --public-ip) PUBLIC_IP="$2"; shift 2 ;;
        --version|-v) TAG="$2"; shift 2 ;;
        --repo|-r) REPO="$2"; shift 2 ;;
        --from-source) FROM_SOURCE=1; shift ;;
        --no-verify) VERIFY_SHA=0; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf '未知参数: %s\n' "$1" >&2; exit 2 ;;
    esac
done

fail() { printf 'lanremote-signal 部署失败: %s\n' "$*" >&2; exit 1; }

[[ "$(uname -s)" == "Linux" ]] || fail "此脚本仅用于 Linux 服务器。"
[[ $EUID -eq 0 ]] || fail "请使用 sudo 或 root 运行此脚本。"
command -v systemctl >/dev/null || fail "需要 systemd 环境。"

# 读取已有本机部署配置（后续通过 GitHub 拉取更新时免重填）
if [[ -f "$CONF_FILE" && ! -L "$CONF_FILE" ]]; then
    # shellcheck source=/dev/null
    source "$CONF_FILE"
    if [[ -z "$PUBLIC_IP" && -n "${LANREMOTE_SIGNAL_PUBLIC_IP:-}" ]]; then
        PUBLIC_IP="$LANREMOTE_SIGNAL_PUBLIC_IP"
    fi
fi

# 首次部署强制输入公网 IP（绝不硬编码任何服务器 IP）
if [[ -z "$PUBLIC_IP" ]]; then
    if [[ ! -t 0 ]]; then
        fail "首次部署必须传入 --public-ip <服务器公网IP>（或在交互式终端输入）。"
    fi
    read -r -p '首次部署：请输入当前服务器的公网 IP: ' PUBLIC_IP
    PUBLIC_IP="${PUBLIC_IP#"${PUBLIC_IP%%[![:space:]]*}"}"
    PUBLIC_IP="${PUBLIC_IP%"${PUBLIC_IP##*[![:space:]]}"}"
fi

[[ -n "$PUBLIC_IP" ]] || fail "服务器公网 IP 不能为空。"
python3 - "$PUBLIC_IP" <<'PY'
import ipaddress, sys
try:
    ip = ipaddress.ip_address(sys.argv[1])
except ValueError:
    raise SystemExit("公网 IP 格式不合法: " + sys.argv[1])
if ip.is_loopback or ip.is_unspecified or ip.is_multicast:
    raise SystemExit("请提供有效的服务器公网 IP，不能为回环/未指定/组播地址。")
PY

# 部署前只读端口冲突体检（仅允许已有 lanremote-signal 进程占用，绝不干扰其他业务）
# 注意：Linux /proc/<pid>/comm 最多 15 字符，ss 会将 "lanremote-signal" 截断为 "lanremote-signa"
if command -v ss >/dev/null 2>&1; then
    conflict="$(ss -H -ulnp '( sport = :17891 or sport = :17892 )' 2>/dev/null | grep -Ev '"lanremote-signa(l)?"' || true)"
    if [[ -n "$conflict" ]]; then
        printf '%s\n' "$conflict" >&2
        fail "检测到 UDP 17891 或 17892 已被其他进程占用，已停止部署以避免干扰已有服务。"
    fi
fi

workdir="$(mktemp -d)"
cleanup() { rm -rf -- "$workdir"; }
trap cleanup EXIT

download_asset_gh() {
    local pattern="$1"
    if [[ "$TAG" == "latest" ]]; then
        gh release download --repo "$REPO" --pattern "$pattern" --dir "$workdir" --clobber
    else
        gh release download "$TAG" --repo "$REPO" --pattern "$pattern" --dir "$workdir" --clobber
    fi
}

download_asset_direct_public() {
    local base_url
    if [[ "$TAG" == "latest" ]]; then
        base_url="https://github.com/${REPO}/releases/latest/download"
    else
        base_url="https://github.com/${REPO}/releases/download/${TAG}"
    fi
    curl -fsSL "${base_url}/lanremote-signal-linux-amd64" -o "$workdir/lanremote-signal-linux-amd64" || return 1
    curl -fsSL "${base_url}/lanremote-signal.service" -o "$workdir/lanremote-signal.service" || return 1
    if [[ $VERIFY_SHA -eq 1 ]]; then
        curl -fsSL "${base_url}/SHA256SUMS.txt" -o "$workdir/SHA256SUMS.txt" 2>/dev/null || rm -f "$workdir/SHA256SUMS.txt"
    fi
    return 0
}

download_asset_curl() {
    command -v curl >/dev/null || fail "缺少 curl。"
    if [[ -z "${GITHUB_TOKEN:-}" ]] && download_asset_direct_public; then
        return 0
    fi
    command -v python3 >/dev/null || fail "缺少 python3。"
    local api_url
    if [[ "$TAG" == "latest" ]]; then
        api_url="https://api.github.com/repos/${REPO}/releases/latest"
    else
        api_url="https://api.github.com/repos/${REPO}/releases/tags/${TAG}"
    fi
    local auth_args=()
    if [[ -n "${GITHUB_TOKEN:-}" ]]; then
        auth_args=(-H "Authorization: Bearer ${GITHUB_TOKEN}")
    fi
    local json="$workdir/release.json"
    curl -fsSL ${auth_args[@]+"${auth_args[@]}"} \
        -H "Accept: application/vnd.github+json" \
        -H "X-GitHub-Api-Version: 2022-11-28" \
        "$api_url" -o "$json" || fail "读取 GitHub Release 失败（请检查网络/代理；若触发 API 限流或使用私有 Fork，请先 gh auth login 或设置 GITHUB_TOKEN）。"

    for asset_name in lanremote-signal-linux-amd64 lanremote-signal.service SHA256SUMS.txt; do
        local url
        url="$(python3 - "$json" "$asset_name" <<'PY'
import json, sys
data = json.load(open(sys.argv[1], encoding="utf-8"))
for item in data.get("assets", []):
    if item["name"] == sys.argv[2]:
        print(item["url"])
        break
PY
)"
        if [[ -n "$url" ]]; then
            curl -fsSL ${auth_args[@]+"${auth_args[@]}"} -H "Accept: application/octet-stream" "$url" -o "$workdir/$asset_name"
        fi
    done
}

verify_file_sha() {
    local name="$1"
    if [[ $VERIFY_SHA -eq 1 && -f "$workdir/SHA256SUMS.txt" ]]; then
        local expected actual
        expected="$(awk -v f="$name" '$2 == f {print $1}' "$workdir/SHA256SUMS.txt")"
        if [[ -n "$expected" ]]; then
            actual="$(sha256sum "$workdir/$name" | awk '{print $1}')"
            [[ "$actual" == "$expected" ]] || fail "SHA-256 校验失败: $name"
            printf 'SHA-256 校验通过: %s\n' "$name"
        fi
    fi
}

new_bin=""
new_service=""

if [[ $FROM_SOURCE -eq 1 ]]; then
    local_script="${BASH_SOURCE[0]:-}"
    [[ -n "$local_script" ]] || fail "--from-source 不能通过管道执行，请在克隆后的仓库目录内运行 sudo ./scripts/deploy_signal_server.sh --from-source。"
    script_root="$(cd -- "$(dirname -- "$local_script")/.." && pwd -P)"
    [[ -f "$script_root/server/CMakeLists.txt" ]] || fail "未找到 server/CMakeLists.txt，请在仓库目录内执行 --from-source。"
    printf '正在以最低优先级单核编译独立 lanremote-signal（不影响已有业务）...\n'
    nice -n 19 ionice -c 3 cmake -S "$script_root/server" -B "$workdir/build-signal" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DOPENSSL_USE_STATIC_LIBS=TRUE
    nice -n 19 ionice -c 3 cmake --build "$workdir/build-signal" -j 1
    new_bin="$workdir/build-signal/lanremote-signal"
    new_service="$script_root/packaging/server/lanremote-signal.service"
else
    [[ "$(uname -m)" == "x86_64" ]] || fail "GitHub 预编译信令二进制仅支持 x86_64，其他架构请加 --from-source。"
    printf '正在从 GitHub (%s @ %s) 拉取 lanremote-signal...\n' "$REPO" "$TAG"
    if command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
        download_asset_gh "lanremote-signal-linux-amd64"
        download_asset_gh "lanremote-signal.service"
        if [[ $VERIFY_SHA -eq 1 ]]; then
            download_asset_gh "SHA256SUMS.txt" || true
        fi
    else
        download_asset_curl
    fi
    [[ -f "$workdir/lanremote-signal-linux-amd64" ]] || fail "Release 中未找到 lanremote-signal-linux-amd64。"
    [[ -f "$workdir/lanremote-signal.service" ]] || fail "Release 中未找到 lanremote-signal.service。"
    verify_file_sha "lanremote-signal-linux-amd64"
    verify_file_sha "lanremote-signal.service"
    new_bin="$workdir/lanremote-signal-linux-amd64"
    new_service="$workdir/lanremote-signal.service"
fi

# 创建 0700 目录与 0600 密钥（严格 32 字节原始二进制；若已存在则绝不覆盖）
install -d -m 0700 "$CONF_DIR"
if [[ ! -f "$PSK_FILE" ]]; then
    command -v openssl >/dev/null || fail "首次生成 PSK 需要 openssl。"
    umask 077
    openssl rand 32 > "$PSK_FILE.tmp"
    chmod 0600 "$PSK_FILE.tmp"
    mv "$PSK_FILE.tmp" "$PSK_FILE"
    printf '已首次生成 32 字节原始私有密钥（0600）：%s\n' "$PSK_FILE"
else
    chmod 0600 "$PSK_FILE"
    printf '已保留既有私有密钥：%s\n' "$PSK_FILE"
fi

# 保存本机部署参数（0600，仅留在本机）
umask 077
cat > "$CONF_FILE.tmp" <<EOF
LANREMOTE_SIGNAL_PUBLIC_IP="${PUBLIC_IP}"
LANREMOTE_REPO="${REPO}"
EOF
chmod 0600 "$CONF_FILE.tmp"
mv "$CONF_FILE.tmp" "$CONF_FILE"

# 原子安装二进制与 systemd 隔离单元（绝不修改 UFW 或其他服务）
install -m 0755 "$new_bin" "$BIN_PATH.new"
mv -f "$BIN_PATH.new" "$BIN_PATH"
install -m 0644 "$new_service" "$SERVICE_PATH"

systemd-analyze verify "$SERVICE_PATH" >/dev/null 2>&1 || true
systemctl daemon-reload
systemctl enable lanremote-signal.service >/dev/null
systemctl restart lanremote-signal.service

sleep 1
systemctl is-active --quiet lanremote-signal.service || fail "lanremote-signal.service 启动失败，请查看 journalctl -u lanremote-signal.service。"

printf '\n=== 部署 / 更新完成 ===\n'
printf '服务器公网 IP : %s\n' "$PUBLIC_IP"
printf '监听 UDP 端口 : 17891（信令主端口）, 17892（NAT 探测辅端口）\n'
printf '资源硬上限    : MemoryMax=24M / CPUQuota=20%% / Nice=19（优先 P2P 直连，仅打洞失败时启加密中继限速 8 Mbps）\n'
systemctl show -p ActiveState -p MainPID -p MemoryCurrent -p MemoryMax lanremote-signal.service
printf '\n请确保云服务器安全组/防火墙已放行入方向 UDP 17891 与 17892。\n'
printf '客户端「公网信令设置」填写：\n'
printf '  - 信令服务器地址: %s\n' "$PUBLIC_IP"
printf '  - 共享密钥 PSK  : 在本机执行以下命令导出 64 位十六进制后复制（绝不提交到 Git）：\n'
printf "      sudo od -An -tx1 -v %s | tr -d ' \\\\n'; echo\n" "$PSK_FILE"
printf '后续升级只需直接重新运行：sudo ./deploy_signal_server.sh\n'
