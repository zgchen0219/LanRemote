#!/usr/bin/env bash
set -euo pipefail

REPO="${LANREMOTE_REPO:-zgchen0219/LanRemote}"
TAG="latest"
VERIFY_SHA=1
SIGNAL_SERVER=""
SIGNAL_PSK=""
RECONFIGURE_WAN=0
SKIP_WAN_SETUP=0

usage() {
    cat <<EOF
LanRemote 一键安装/更新脚本（支持 macOS Apple Silicon、Ubuntu 24.04 / 22.04）

用法:
  ./update_lanremote.sh [选项]

选项:
  --version, -v <tag>           指定版本标签（默认 latest）
  --repo, -r <owner/name>       指定 GitHub 仓库（默认 zgchen0219/LanRemote）
  --signal-server <ip/host>     首次部署或更新时写入自建信令服务器公网 IP（绝不硬编码）
  --signal-psk <64hex>          配合 --signal-server 写入 64 位十六进制 PSK（本地 0600 保存）
  --reconfigure-wan             重新交互配置公网信令服务器 IP 与 PSK
  --skip-wan-setup              跳过首次部署交互式公网配置引导
  --no-verify                   跳过 SHA-256 校验

认证方式（公开仓库免认证直接拉取；私有 Fork 或避免 API 限流时可选）:
  1. 在本机登录 GitHub CLI：gh auth login
  2. 或通过环境变量提供只读 Token：
     GITHUB_TOKEN=github_pat_xxx ./update_lanremote.sh
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --version|-v) TAG="$2"; shift 2 ;;
        --repo|-r) REPO="$2"; shift 2 ;;
        --signal-server) SIGNAL_SERVER="$2"; shift 2 ;;
        --signal-psk) SIGNAL_PSK="$2"; shift 2 ;;
        --reconfigure-wan) RECONFIGURE_WAN=1; shift ;;
        --skip-wan-setup) SKIP_WAN_SETUP=1; shift ;;
        --no-verify) VERIFY_SHA=0; shift ;;
        -h|--help) usage; exit 0 ;;
        *) printf '未知参数: %s\n' "$1" >&2; exit 2 ;;
    esac
done

fail() { printf 'LanRemote 更新失败: %s\n' "$*" >&2; exit 1; }

os="$(uname -s)"
arch="$(uname -m)"
pattern=""

if [[ "$os" == "Darwin" ]]; then
    [[ "$arch" == "arm64" ]] || fail "当前 Release 仅提供 Apple Silicon (arm64) 预编译包，本机架构为 $arch。"
    pattern="LanRemote-*-macos-arm64.dmg"
elif [[ "$os" == "Linux" ]]; then
    [[ "$arch" == "x86_64" ]] || fail "当前 Release 仅提供 amd64/x86_64 预编译包，本机架构为 $arch。"
    [[ -r /etc/os-release ]] || fail "无法读取 /etc/os-release。"
    # shellcheck source=/dev/null
    source /etc/os-release
    [[ "${ID:-}" == "ubuntu" ]] || fail "当前预编译包面向 Ubuntu，检测到系统为 ${ID:-unknown}。"
    case "${VERSION_ID:-}" in
        24.04|22.04) pattern="lanremote_*_ubuntu${VERSION_ID}_amd64.deb" ;;
        *) fail "当前预编译包支持 Ubuntu 22.04 / 24.04，本机为 Ubuntu ${VERSION_ID:-unknown}。" ;;
    esac
else
    fail "暂不支持的操作系统: $os"
fi

workdir="$(mktemp -d)"
cleanup() { rm -rf -- "$workdir"; }
trap cleanup EXIT

download_with_gh() {
    local target="$1"
    if [[ "$TAG" == "latest" ]]; then
        gh release download --repo "$REPO" --pattern "$target" --dir "$workdir" --clobber
    else
        gh release download "$TAG" --repo "$REPO" --pattern "$target" --dir "$workdir" --clobber
    fi
}

download_direct_public() {
    local resolved_tag="$TAG"
    if [[ "$resolved_tag" == "latest" ]]; then
        local effective_url
        effective_url="$(curl -fsSLI -o /dev/null -w '%{url_effective}' "https://github.com/${REPO}/releases/latest" 2>/dev/null || true)"
        if [[ "$effective_url" == *"/releases/tag/"* ]]; then
            resolved_tag="${effective_url##*/}"
        else
            return 1
        fi
    fi
    local ver="${resolved_tag#v}"
    local exact_name=""
    if [[ "$os" == "Darwin" ]]; then
        exact_name="LanRemote-${ver}-macos-arm64.dmg"
    else
        exact_name="lanremote_${ver}_ubuntu${VERSION_ID}_amd64.deb"
    fi
    local base_url="https://github.com/${REPO}/releases/download/${resolved_tag}"
    curl -fsSL "${base_url}/${exact_name}" -o "$workdir/$exact_name" || {
        rm -f "$workdir/$exact_name"
        return 1
    }
    if [[ $VERIFY_SHA -eq 1 ]]; then
        curl -fsSL "${base_url}/SHA256SUMS.txt" -o "$workdir/SHA256SUMS.txt" 2>/dev/null || rm -f "$workdir/SHA256SUMS.txt"
    fi
    return 0
}

download_with_curl() {
    command -v curl >/dev/null || fail "缺少 curl。"
    if [[ -z "${GITHUB_TOKEN:-}" ]] && download_direct_public; then
        return 0
    fi
    command -v python3 >/dev/null || fail "缺少 python3（用于解析 GitHub Release API）。"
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
        "$api_url" -o "$json" || fail "读取 Release 信息失败（请检查网络/代理；若触发 API 限流或使用私有 Fork，请先 gh auth login 或设置 GITHUB_TOKEN）。"

    local asset_info
    asset_info="$(python3 - "$json" "$pattern" <<'PY'
import fnmatch, json, sys
data = json.load(open(sys.argv[1], encoding="utf-8"))
pat = sys.argv[2]
for asset in data.get("assets", []):
    if fnmatch.fnmatch(asset["name"], pat):
        print(f"{asset['name']}\t{asset['url']}")
        break
PY
)"
    [[ -n "$asset_info" ]] || fail "Release 中未找到匹配 ${pattern} 的安装包。"
    local name url
    name="$(printf '%s' "$asset_info" | cut -f1)"
    url="$(printf '%s' "$asset_info" | cut -f2)"
    curl -fsSL ${auth_args[@]+"${auth_args[@]}"} -H "Accept: application/octet-stream" "$url" -o "$workdir/$name"

    local sha_url
    sha_url="$(python3 - "$json" <<'PY'
import json, sys
data = json.load(open(sys.argv[1], encoding="utf-8"))
for asset in data.get("assets", []):
    if asset["name"] == "SHA256SUMS.txt":
        print(asset["url"])
        break
PY
)"
    if [[ -n "$sha_url" ]]; then
        curl -fsSL ${auth_args[@]+"${auth_args[@]}"} -H "Accept: application/octet-stream" "$sha_url" -o "$workdir/SHA256SUMS.txt"
    fi
}

printf '正在从 %s (%s) 下载匹配 %s 的安装包...\n' "$REPO" "$TAG" "$pattern"
if command -v gh >/dev/null && gh auth status >/dev/null 2>&1; then
    download_with_gh "$pattern"
    if [[ $VERIFY_SHA -eq 1 ]]; then
        download_with_gh "SHA256SUMS.txt" || true
    fi
else
    download_with_curl
fi

shopt -s nullglob
files=("$workdir"/$pattern)
shopt -u nullglob
[[ ${#files[@]} -eq 1 ]] || fail "未能唯一定位下载的安装包（匹配数: ${#files[@]}）。"
pkg="${files[0]}"
pkg_name="$(basename "$pkg")"

if [[ $VERIFY_SHA -eq 1 && -f "$workdir/SHA256SUMS.txt" ]]; then
    expected="$(awk -v f="$pkg_name" '$2 == f {print $1}' "$workdir/SHA256SUMS.txt")"
    if [[ -n "$expected" ]]; then
        if [[ "$os" == "Darwin" ]]; then
            actual="$(shasum -a 256 "$pkg" | awk '{print $1}')"
        else
            actual="$(sha256sum "$pkg" | awk '{print $1}')"
        fi
        [[ "$actual" == "$expected" ]] || fail "SHA-256 校验失败: $pkg_name"
        printf 'SHA-256 校验通过: %s\n' "$pkg_name"
    fi
fi

if [[ "$os" == "Linux" ]]; then
    printf '正在停止旧版 lanremote 进程并安装 %s ...\n' "$pkg_name"
    pkill -x lanremote >/dev/null 2>&1 || true
    chmod 0755 "$workdir"
    chmod 0644 "$pkg"
    sudo apt-get update || printf '提示：部分 APT 软件源更新失败，尝试继续安装本地安装包...\n' >&2
    sudo apt-get install -y --reinstall "$pkg"
    printf '\n安装完成！当前版本：%s\n' "$(lanremote --version)"
    printf '启动命令：lanremote &\n'
elif [[ "$os" == "Darwin" ]]; then
    printf '正在退出旧版 LanRemote 并安装 %s 到 /Applications/LanRemote.app ...\n' "$pkg_name"
    osascript -e 'tell application "LanRemote" to quit' >/dev/null 2>&1 || true
    pkill -x lanremote >/dev/null 2>&1 || true
    sleep 1
    mount_point="$workdir/mnt"
    mkdir -p "$mount_point"
    hdiutil attach "$pkg" -nobrowse -readonly -mountpoint "$mount_point" >/dev/null
    detach_dmg() { hdiutil detach "$mount_point" -quiet >/dev/null 2>&1 || true; }
    trap 'detach_dmg; cleanup' EXIT
    rm -rf /Applications/LanRemote.app
    ditto "$mount_point/LanRemote.app" /Applications/LanRemote.app
    detach_dmg
    xattr -dr com.apple.quarantine /Applications/LanRemote.app >/dev/null 2>&1 || true
    printf '\n安装完成！当前版本：%s\n' "$(/Applications/LanRemote.app/Contents/MacOS/lanremote --version)"
    printf '启动命令：open /Applications/LanRemote.app\n'
    printf '提示：若本机需要被控且更新后提示重新授权，可执行：\n'
    printf '  tccutil reset ScreenCapture com.lanremote.app && tccutil reset Accessibility com.lanremote.app\n'
fi

configure_wan_if_needed() {
    local cfg_dir cfg_file existing_host=""
    if [[ "$os" == "Darwin" ]]; then
        cfg_dir="$HOME/Library/Application Support/LanRemote"
    else
        cfg_dir="$HOME/.config/lanremote"
    fi
    cfg_file="$cfg_dir/wan_config.json"

    if [[ -f "$cfg_file" && ! -L "$cfg_file" ]] && command -v python3 >/dev/null 2>&1; then
        existing_host="$(python3 - "$cfg_file" <<'PY' 2>/dev/null || true
import json, sys
try:
    doc = json.load(open(sys.argv[1], encoding="utf-8"))
    if isinstance(doc, dict):
        print((doc.get("signal_host") or "").strip())
except Exception:
    pass
PY
)"
    fi

    if [[ -n "$existing_host" && $RECONFIGURE_WAN -eq 0 && -z "$SIGNAL_SERVER" && -z "$SIGNAL_PSK" ]]; then
        printf '已保留本机既有公网配置（%s）与信任列表，无需重新输入服务器 IP。\n' "$cfg_file"
        return 0
    fi

    if [[ $SKIP_WAN_SETUP -eq 1 && -z "$SIGNAL_SERVER" && -z "$SIGNAL_PSK" ]]; then
        return 0
    fi

    local target_host="$SIGNAL_SERVER"
    local target_psk="$SIGNAL_PSK"
    target_host="${target_host#"${target_host%%[![:space:]]*}"}"
    target_host="${target_host%"${target_host##*[![:space:]]}"}"
    if [[ -z "$target_host" ]]; then
        if [[ ! -t 0 ]]; then
            printf '首次部署提示：尚未配置公网信令服务器，请在 LanRemote 主窗口「公网信令设置」中输入服务器公网 IP 与 PSK。\n'
            return 0
        fi
        printf '\n=== 首次部署公网信令配置（不会上传到仓库，仅 0600 保存在本机）===\n'
        read -r -p '请输入自建信令服务器公网 IP 或域名（直接回车跳过，稍后在界面填）: ' target_host
        target_host="${target_host#"${target_host%%[![:space:]]*}"}"
        target_host="${target_host%"${target_host##*[![:space:]]}"}"
        if [[ -z "$target_host" ]]; then
            printf '已跳过公网信令配置，稍后可在 LanRemote 主窗口「公网信令设置」中填写。\n'
            return 0
        fi
    fi

    if [[ -z "$target_psk" && -t 0 ]]; then
        read -r -s -p '请输入 64 位十六进制 PSK（输入不可见；留空可稍后在界面填）: ' target_psk
        printf '\n'
    fi

    target_psk="$(printf '%s' "$target_psk" | tr -d '[:space:]')"
    if [[ -n "$target_psk" && ! "$target_psk" =~ ^[0-9a-fA-F]{64}$ ]]; then
        fail "PSK 格式错误：必须为 64 位十六进制字符（32 字节）。"
    fi

    command -v python3 >/dev/null 2>&1 || fail "写入 wan_config.json 需要 python3。"
    mkdir -p "$cfg_dir"
    LANREMOTE_CFG_HOST="$target_host" LANREMOTE_CFG_PSK="$target_psk" python3 - "$cfg_file" <<'PY'
import json, os, pathlib, stat, sys, tempfile

path = pathlib.Path(sys.argv[1])
if path.is_symlink():
    raise SystemExit("拒绝写入符号链接: " + str(path))

doc = {}
if path.is_file():
    try:
        loaded = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(loaded, dict):
            doc = loaded
    except Exception:
        doc = {}

host = os.environ.get("LANREMOTE_CFG_HOST", "").strip()
psk = os.environ.get("LANREMOTE_CFG_PSK", "").strip()
if host:
    doc["signal_host"] = host
doc.setdefault("signal_port", 17891)
doc.setdefault("signal_aux_port", 17892)
doc.setdefault("signal_ipv6_host", "")
if psk:
    doc["psk_hex"] = psk.lower()
else:
    doc.setdefault("psk_hex", "")
doc.setdefault("access_policy", "trusted_only")
doc.setdefault("bypass_tun_proxy", True)
doc.setdefault("prevent_sleep_on_wan", False)
doc.setdefault("enabled", bool(doc.get("signal_host")) and bool(doc.get("psk_hex")))
doc.setdefault("recent_wan_peers", [])

fd, tmp = tempfile.mkstemp(prefix=path.name + ".", dir=str(path.parent))
try:
    os.fchmod(fd, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        handle.write(json.dumps(doc, ensure_ascii=False, indent=2) + "\n")
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(tmp, path)
except Exception:
    try:
        os.unlink(tmp)
    except OSError:
        pass
    raise
PY
    printf '已安全写入本机公网配置（0600）：%s\n' "$cfg_file"
}

configure_wan_if_needed
