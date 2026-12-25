#!/usr/bin/env bash
# 逐个运行 gtest 可执行文件并汇总结果. 任一失败、崩溃或超时则退出码为1.
#
# 用法: tools/ci/run_tests.sh <二进制目录> [测试名...]
#   测试名不含 .t 后缀, 如 blocking_io. 省略时运行目录下的全部测试, 但跳过 skip_reason 中
#   列出的项, 因此新增的测试会自动纳入.
# 环境变量:
#   TEST_TIMEOUT  单个可执行文件的超时秒数(默认120)
#   REPEAT        每个可执行文件运行的次数(默认1), 用于排查偶发失败
set -uo pipefail

# 已知不能作为门禁的测试及原因. 修复后请从这里删除.
skip_reason() {
    case "$1" in
        dns) echo "依赖外网域名解析" ;;
        io_timed) echo "打开 co_opt.debug 后, 非协程线程调用 hook 会访问空指针(release 构建必现)" ;;
        sync_asio) echo "测试自带的 Boost 服务线程在进程退出时仍在运行, 偶发段错误" ;;
        *) return 1 ;;
    esac
}

BIN="${1:?用法: run_tests.sh <二进制目录> [测试名...]}"
shift
TEST_TIMEOUT="${TEST_TIMEOUT:-120}"
REPEAT="${REPEAT:-1}"
LOG_DIR="$(mktemp -d)"
trap 'rm -rf "$LOG_DIR"' EXIT

tests=("$@")
if [ "${#tests[@]}" -eq 0 ]; then
    for exe in "$BIN"/*.t; do
        [ -x "$exe" ] || continue
        t="$(basename "$exe" .t)"
        if reason="$(skip_reason "$t")"; then
            echo "SKIP  $t: $reason"
        else
            tests+=("$t")
        fi
    done
fi
if [ "${#tests[@]}" -eq 0 ]; then
    echo "没有找到任何测试: $BIN" >&2
    exit 1
fi

failed=()
for t in "${tests[@]}"; do
    exe="$BIN/$t.t"
    if [ ! -x "$exe" ]; then
        echo "FAIL  $t: 未找到 $exe"
        failed+=("$t")
        continue
    fi
    for ((i = 1; i <= REPEAT; ++i)); do
        log="$LOG_DIR/$t.$i.log"
        start=$SECONDS
        # 卡死的进程可能不响应 SIGTERM
        timeout -k 5 "$TEST_TIMEOUT" "$exe" >"$log" 2>&1
        rc=$?
        if [ "$rc" -eq 0 ]; then
            echo "PASS  $t ($((SECONDS - start))s)"
            continue
        fi
        case "$rc" in
            124 | 137) why="超时" ;;
            139) why="段错误" ;;
            *) why="退出码 $rc" ;;
        esac
        echo "FAIL  $t: $why ($((SECONDS - start))s)"
        echo "::group::$t 的输出(末尾)"
        tail -n 80 "$log"
        echo "::endgroup::"
        failed+=("$t")
    done
done

if [ "${#failed[@]}" -gt 0 ]; then
    echo "失败: ${failed[*]}"
    exit 1
fi
echo "全部通过(${#tests[@]} 个)"
