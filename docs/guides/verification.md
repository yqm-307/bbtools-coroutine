# `bbtools-coroutine` 冷启动验证手册

本文面向新会话与冷启动 Agent，按 `Launch / Doctor / Drive / Evidence / Cleanup / Gotchas` 收敛本仓日常可重复执行的验证入口；不替代 [CI 说明](ci.md)、[测试规范](testing.md) 或 [协程安全检查指南](safety-check.md) 中的权威契约。

## Launch（准备构建与隔离环境）

1. 新 clone / worktree 先初始化子模块：
   ```bash
   git submodule update --init --recursive
   ```
2. 确认 Boost 1.90 `context` 依赖已就绪（根 `CMakeLists.txt` 声明为 `REQUIRED`；若系统未安装，可用 `bash scripts/ci/prepare_boost.sh <不存在的新前缀>` 按锁定 SHA256 源码构建，完成后由调用方自行导出 `BOOST_ROOT`/`CMAKE_PREFIX_PATH`/`LD_LIBRARY_PATH`，详见 [CI 说明](ci.md) §4）。
3. Linux 本地 Release + 测试构建（遵守 `AGENTS.md` 固定并发 2 与 `flock` 队列）：
   ```bash
   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DNEED_TEST=ON -DNEED_BENCHMARK=OFF -DNEED_EXAMPLE=OFF \
     -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
   flock /tmp/bbt-build.lock cmake --build build --parallel 2
   ```
   如需真实客户端验收，追加 `-DNEED_EXAMPLE=ON` 并构建 `echo_server`、`co_with_hiredis`。

## Doctor（只读自检）

驱动测试或工具前，先确认环境前置就绪：

```bash
git status --short --branch
python3 -B -c "import sys, yaml; print(sys.version.split()[0], yaml.__version__)"
cmake --version | head -1 && ninja --version && ccache --version | head -1
clang-format --version   # 格式门禁固定 23.1.3
```

## Drive（常用验证入口）

| 场景 | 命令 | 判据 |
| --- | --- | --- |
| 冒烟（构建后快验） | `bash scripts/ci/run_test_profile.sh --build-dir build --profile smoke --timeout 120 --require-count 1` | 注册集 = 实跑集，0 failed / 0 skipped |
| 定向回归 | `bash scripts/ci/run_test_profile.sh --build-dir build --profile focused --regex '^coroutine\.coeventvalue$' --timeout 120 --require-count 1` | 同上 |
| 本地全量回归 | `bash scripts/ci/run_test_profile.sh --build-dir build --profile full` | 默认排除 `live` 与 `perf` |
| CI 与发布工具自测 | `python3 -B scripts/test_release_gate.py && python3 -B -m unittest discover -s scripts/ci -p 'test_*.py'` | 全过（含离线属性测试与 workflow 契约） |
| 协程检查测试（离线 Oracle 自验） | `python3 -B -m unittest discover -s scripts/checks/tests -v -k OracleSelfTest` | 无需 `BBT_CHECK` / `clangd` |
| 协程检查测试（完整插件验收） | 按 [safety-check.md](safety-check.md) 用 `scripts/ci/prepare_safety_check.sh` 在工作区外准备 `BBT_CHECK`、`BBTCO_PLUGIN` 与 `clangd 23.1.0` 后执行 `BBT_CHECK="$BBT_CHECK" python3 -B -m unittest discover -s scripts/checks/tests -v` | 38 项全过 |
| 文档与格式检查 | `python3 -B -I scripts/ci/check_docs.py --root . --readme-max 200 && bash scripts/ci/check_format.sh --staged` | 退出码 0 |
| 真实客户端验收 | `python3 -B scripts/acceptance_real_clients.py --echo-server ./build/bin/examples/echo_server --hiredis ./build/bin/examples/co_with_hiredis` | 须备本地测试 Redis；缺 Redis 发布 Gate 必败 |

多目标定向回归示例（含正则 `|` 时放在代码块中执行，避免 Markdown 表格转义问题）：

```bash
bash scripts/ci/run_test_profile.sh --build-dir build --profile focused \
  --regex '^coroutine\.(coeventvalue|combined_wait|poller)$' --timeout 120 --require-count 3
```

## Evidence（留证要求）

- 报告实际执行的完整命令、退出码、候选 `git rev-parse HEAD`（含未提交差异状态）与测试分母（注册 / 筛选 / 实跑 / 跳过 / 通过）。
- 涉及 `smoke`/`focused`/`full` 时优先保留 `build/junit-<profile>.xml` 摘要，不拿旧构建或局部定向通过外推全量。
- 推送前遵循 `.config/bbt-git-hooks/pre-push`：代码提交独立审查后，单独提交 `.config/review-tickets/<YYYY-MM-DD>/<CODE_SHA>.json`，禁用 `--no-verify`。

## Cleanup（无残留清理）

- 临时构建目录（如 `build/`）已被 `.gitignore` 忽略；若创建了独立临时目录（`mktemp -d`），结束时仅清理自己创建的目录。
- 严禁按进程名强杀他人进程；如启动测试 Redis 或 `echo_server`，仅停止本轮启动的 PID。

## Gotchas（常见陷阱）

1. **直接跑 `scripts/checks/tests` 报错 `setUpClass` / `ModuleNotFoundError`**：完整套件依赖 `BBT_CHECK` 与配套 `clangd`（见 [scripts/checks/tests/README.md](../../scripts/checks/tests/README.md)）；无插件环境只能跑 `-k OracleSelfTest` 或 `-k SafetyFixtureSyntax`，不得把未跑项当作通过。
2. **本地 `ctest` 并发限制**：非计时契约与 `worker_stall` 等用例受时序影响，统一使用 `ctest -j1`（或 `run_test_profile.sh`）。
3. **仓库根目录 `.worktrees/` 下旧分支不会干扰 `check_docs.py`**：仅在根目录通过 `ROOT_SKIP_DIRS` 跳过（嵌套同名 `.worktrees/` 仍正常检查）；但清理旧 worktree 前仍须先盘点确认无未保全改动。
