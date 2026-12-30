#!/usr/bin/env bash
# Run as the owner of the existing SwarmIO checkout, with s6-opt4/ present.
set -euo pipefail
branch=v2-readftl-stage2-opt4
base=ad8f5a8ca2f1d72b3eda8fe0d3515fe2d12b8582
if [[ $EUID == 0 || ! -f s6-opt4/go.py || ! -f src/ftl/event.c ]]; then
    echo "请在 ~/SwarmIO 根目录用普通用户运行 bash s6-opt4/setup.sh" >&2
    exit 1
fi
if ! git merge-base --is-ancestor "$base" "$branch"; then
    echo "分支 $branch 不存在或不包含基准 $base。请先取得包含 Opt3 基准提交的分支。" >&2
    exit 1
fi
git -c submodule.recurse=false switch --no-recurse-submodules "$branch"
case "${1:-build}" in
    build|test) python3 -B s6-opt4/go.py "${1:-build}" ;;
    *) echo "用法 bash s6-opt4/setup.sh [build|test]" >&2; exit 1 ;;
esac
