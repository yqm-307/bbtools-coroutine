#!/usr/bin/env bash
# 在扫描根外准备 CI 使用的固定检查工具与当前检出的插件。
set -euo pipefail

check_home=${1:?Usage: prepare_safety_check.sh ABSOLUTE_CHECK_HOME}
cd "$(git rev-parse --show-toplevel)"
toolkit=third-party/bbtools-pub/third-party/bbt-agent-toolkit
clangd_version=23.1.0
clangd_zip="clangd-linux-$clangd_version.zip"
clangd_sha256=e53b1a96196095faedb7642cf64964f7fb9ad4a0c1f00dd2c172a3d9dcbafdfd

mkdir "$check_home"
mkdir "$check_home/toolkit" "$check_home/coroutine"
git -C "$toolkit" archive HEAD tools/lint | tar -x -C "$check_home/toolkit"
git archive HEAD scripts/checks/plugin.py scripts/checks/plugin.json | tar -x -C "$check_home/coroutine"

cd "$check_home"
curl --fail --silent --show-error --location --retry 3 --max-time 120 \
    "https://github.com/clangd/clangd/releases/download/$clangd_version/$clangd_zip" -o "$clangd_zip"
printf '%s  %s\n' "$clangd_sha256" "$clangd_zip" | sha256sum --check --strict
unzip -q "$clangd_zip"
"$check_home/clangd_$clangd_version/bin/clangd" --version
