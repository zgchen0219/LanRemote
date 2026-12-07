#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
用法:
  ./scripts/release.sh <version> [--no-push]

示例:
  ./scripts/release.sh 0.2.0
  ./scripts/release.sh v0.2.0

说明:
  1. 更新 CMakeLists.txt 中的 project(LanRemote VERSION <version>)
  2. 提交版本变更并创建 Git 标签 v<version>
  3. 推送分支与标签到 origin，自动触发 GitHub Actions 构建 macOS / Ubuntu 24.04 / Ubuntu 22.04 安装包
EOF
}

if [[ $# -lt 1 || "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
    usage
    exit 0
fi

raw_version="$1"
shift
no_push=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-push) no_push=1 ;;
        *) printf '未知参数: %s\n' "$1" >&2; exit 2 ;;
    esac
    shift
done

version="${raw_version#v}"
if [[ ! "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    printf '版本号格式错误: %s（需要形如 0.2.0 或 v0.2.0）\n' "$raw_version" >&2
    exit 1
fi
tag="v${version}"

root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd -- "$root"

if git rev-parse "$tag" >/dev/null 2>&1; then
    printf '标签 %s 已存在，请使用新的版本号。\n' "$tag" >&2
    exit 1
fi

if ! git diff --quiet || ! git diff --cached --quiet; then
    printf '工作区存在未提交的修改，请先 git commit 后再发布。\n' >&2
    git status --short >&2
    exit 1
fi

python3 - "$root/CMakeLists.txt" "$version" <<'PY'
import pathlib, re, sys
path = pathlib.Path(sys.argv[1])
version = sys.argv[2]
text = path.read_text(encoding="utf-8")
updated, count = re.subn(
    r"(project\(LanRemote\s+VERSION\s+)[0-9]+\.[0-9]+\.[0-9]+(\s+LANGUAGES\s+(?:C\s+)?CXX\))",
    rf"\g<1>{version}\g<2>",
    text,
    count=1,
)
if count != 1:
    raise SystemExit("未能在 CMakeLists.txt 中匹配到 project(LanRemote VERSION ...)")
path.write_text(updated, encoding="utf-8")
PY

if ! git diff --quiet -- CMakeLists.txt; then
    git add CMakeLists.txt
    git commit -m "chore: bump version to ${tag}"
fi

git tag -a "$tag" -m "Release ${tag}"
printf '已创建标签 %s。\n' "$tag"

if [[ $no_push -eq 0 ]]; then
    branch="$(git rev-parse --abbrev-ref HEAD)"
    git push origin "$branch"
    git push origin "$tag"
    printf '已推送 %s 与 %s，GitHub Actions 正在自动打包各平台安装包。\n' "$branch" "$tag"
    printf '查看进度：gh run list --limit 3  或  gh run watch\n'
else
    printf '已按 --no-push 跳过推送。手动推送命令：git push origin HEAD && git push origin %s\n' "$tag"
fi
