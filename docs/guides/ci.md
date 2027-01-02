# bbtools-coroutine CI 说明

本文是 bbtools-coroutine 持续集成的唯一落点文档（原 `docs/ci-guide.md`、
`agent-docs/formal-ci.md`、`agent-docs/perf-check-wiring.md` 已收敛至此）。它描述
`.github/workflows/` 下各 workflow 的组成、门禁清单、判定语义与本地复现命令；
workflow 文件本身是权威定义，本文不复制其步骤，只给门禁索引与语义。

## 1. 组成

| 文件 | 作用 |
|---|---|
| `.github/workflows/ci.yml` | 普通 CI 入口（workflow 名 `CI`）：`pull_request`/`push` 到 `main` 时运行 `changes → docs-check → build-test（smoke + 必要 focused）→ perf-regression → result`（perf-regression 仅 perf 位为真时跑） |
| `.github/workflows/ci.yml 的 docs-check job` | 文档类路径上的轻量快速反馈（<5min：空格 diff 检查 + 密钥扫描，fail-closed） |
| `.github/workflows/memcheck.yml` | 内存检测：每周五 17:30（UTC+8）定时 + `workflow_dispatch`，跑在 hosted `ubuntu-24.04`（原 `arc-s4-memcheck` 连续排队超时已迁回 hosted） |
| `.github/workflows/release.yml` | 发布 Gate：`workflow_dispatch` 触发，Release 构建 + 全量 CTest + 真实客户端验收 + 性能 Gate + 可配置时长压测 + 基线写入 |
| `.github/workflows/docs.yml` | API 文档导出：main 上 `CI` 成功后（`workflow_run`）构建并发布 Pages，相关 PR 只构建报告；见 §10 |
| `scripts/docs/` | 文档导出入口 `build_docs.sh`、`Doxyfile`、AI 版转换 `export_ai_docs.py`、模块配置 `modules.json`（见 §10） |
| `scripts/ci/changed_files.py` | 从真实 git diff 归一受限变更集，完成路径分类（docs-only/code/unknown）、perf 触发位与 focused 正则输出（见 §2） |
| `scripts/ci/result.py` | result job 的本仓内联汇总：needs.*.result → verdict，fail-closed（见 §3） |
| `scripts/ci/prepare_boost.sh` | 按锁定版本/sha256 源码构建 Boost 1.90 `context` 到工作区私有前缀；可选 `BOOST_SOURCE_CACHE` 复用**已校验**的源码归档（见 §4） |
| `scripts/ci/run_memcheck.py` + `build_memcheck_target.sh` | memcheck 环境前置校验、`mem_check_test` 构建与判定（见 §6） |
| `scripts/ci/run_smoke.py` / `run_soak.py` | 冒烟/soak harness（构建 + ctest + 报告落 `tests/reports/`） |
| `scripts/ci/run_test_profile.sh` | 统一测试执行入口：`--profile smoke|focused|full`，选集非空 → ctest → JUnit 校验注册集=实跑集，skipped/failure 判红 |
| `scripts/ci/perf_contract.py` | 统一性能报告 schema、环境指纹比较、阈值判定、基线写闸门（见 §5） |
| `scripts/ci/check_docs.py` | docs 检查：相对链接有效、docs 文件名无过程编号、README ≤200 行、ADR 编号唯一 |
| `scripts/ci/check_format.sh` | 共用 `scripts/ci/format_cpp.py` 的整仓只读检查（阻断）；`--staged` 读 Git 暂存区源码，供提交前钩子用。`format_cpp.py` 转发到 pub 的 `tools/format/format-cpp.py`，与推送门禁共用一份实现，需先初始化 `third-party/bbtools-pub` |
| `scripts/ci/test_changed_files.py` | 分类规则 + perf 触发位 + result 契约单测（仅标准库） |
| `scripts/ci/test_check_docs.py` | check_docs 正反例单测 |
| `scripts/ci/test_formal_ci.py` | 现役 workflow 的离线冒烟与文本/结构契约测试 |
| `scripts/ci/test_ci_cache.py` | `prepare_boost.sh` 源码归档缓存行为（命中/损坏/缺失/禁用/符号链接/校验失败） |
| `scripts/ci_perf_check.py` | 性能测量 driver：构建树 → 六模块统一 JSON 报告；`--strict-comparable --gate-enabled` 为严格门禁模式 |
| `scripts/record_baseline.py` / `run_fatigue.py` / `run_parallel_stress.sh` | 正式基线记录/趋势检查、串行疲劳、六模块并行压测 |

**分类/结果 callee 链已退役（方案 D3）**：`plan`/`result` 原经
`yqm-307/bbt-framework/.github/workflows/bbtools-classify-v1.yml` 复用完成；
分类规则已由 `scripts/ci/changed_files.py` 承载，结果判定由 `scripts/ci/result.py`
承载；`uses:` callee 接线已随 workflow 重写移除。

## 2. 路径分类与 perf 触发位（changes job）

`changed_files.py` 把真实仓库 diff（PR 三点 `origin/<base>...HEAD`；push
`before..sha`，首推回退 `HEAD^..HEAD`；使用 `git diff --no-renames --name-only -z`，
确保重命名同时检查旧路径与新路径）归一为仓库相对路径列表，并按下列规则分类：

| 路径形状 | 判定 |
|---|---|
| `CMakeLists.txt`、`.clang-format`、`.clang-format-ignore`、`.gitattributes`、`.gitmodules`（任意目录，优先于 `docs/` 前缀） | code |
| `*.cmake`、`*.py` | code |
| `.github/workflows/**` | code |
| `docs/` 前缀、`*.md`/图片/`*.txt`、`LICENSE` 等根目录文书及 `.gitignore`/`.editorconfig` | doc |
| 其余（源码、脚本、锁文件等） | code |

变更集判定：**全部路径为 doc → `docs-only`**；含任一 code 路径 → `code`；空集或分类器
非 ok（diff 失败/未知 revision/超预算：>3000 文件或 >60KB JSON，整集回退不裁剪假子集）
→ `unknown`，保守执行全部。只有 `docs-only` 允许跳过编译与单测。

**safety_plugin_tests 触发位**：真实源码安全检查 `coroutine_safety_check` 在 `build-test` 每次必跑；
`scripts/checks/tests`（38 项 `clangd` 插件自测）仅在触及 `scripts/checks/**`、`scripts/ci/prepare_safety_check.sh`、
`cmake/CoSafetyCheck.cmake`、`third-party/bbtools-pub`、`CMakeLists.txt`、`.github/workflows/ci.yml`、
`scripts/checks/plugin.json` 中钉住的 17 个契约头文件（动态读取作为单一真源；读取失败时保守回退至全部 `bbt/coroutine/**`），
或 `unknown`/空集时执行。

**perf 触发位**（`perf` 输出，`true`/`false`）——只有会影响性能测量结论的改动才触发
性能回归检查（方案 D4）：

| 路径 | 触发 |
|---|---|
| `bbt/**` | 被测运行时源码 → true |
| `benchmarks/**` | 被测驱动 `unified_stress` 及其构件 → true |
| `benchmark_test/**` | 历史旧名（已改名 `benchmarks/`），经兼容映射折回新名 → true |
| `scripts/ci_perf_check.py`、`scripts/ci/perf_contract.py`、`scripts/ci/ci_common.py`、`scripts/ci/prepare_boost.sh`、`scripts/record_baseline.py`、`scripts/run_fatigue.py`、`scripts/run_parallel_stress.sh` | 测量/判定/工具链脚本 → true |
| 根 `CMakeLists.txt`（仅根，全局编译选项） | true |
| `tests/`、`docs/`、`examples/`、其他 `scripts/`、`.github/workflows/` 等 | false（不触发） |

分类器非 ok 或变更集为空/超预算时 `perf=true`：保守执行，绝不擅自免测。

## 3. 结果汇聚（result job）

`result.py` 把 `needs.*.result` 汇总为唯一 required check 判定，fail-closed：

- `required` 集合必须非空（空即拒绝，防「全跳过变绿」）；
- 任一 required 为 `failure`/`cancelled`/缺失/`skipped` → verdict=failure；
- results 出现 required∪optional 之外的 job 或非法状态值 → 拒绝；
- optional 非 success 时：`skipped`/缺失仅当该 job 被列入调用方显式声明的
  `expected_skips` 才放行（payload 里没有「按分类自动放行」的语义）；
- 无任何真实 success 不得判绿；
- verdict=failure → 退出码 1；契约拒绝 → 退出码 3。

现役 result job `if: ${{ always() }}` 运行，`needs` 覆盖 `changes`、`docs-check`、
`build-test`、`perf-regression` 四个 job（含 skipped 结果），不构造假状态、不省略键。
heredoc 按 job 触发条件推导 `expected_skips`：

- `build-test` 仅当 `classification=docs-only`（docs-only PR 的显式跳过）；
- `perf-regression` 在 `perf=false`（未触发）或 `workflow_dispatch` 时正常跳过；
  维护者豁免只放行真实的 `skipped`，不放行缺失、失败或取消。条件见 §5。

**perf 触发时默认 fail-closed**：意外 skipped、缺失和失败都判红。changes 失败时
CLASSIFICATION/PERF 回退 `unknown`/`true`，豁免不能生效。

## 4. 编译与单元测试（build job，`编译 & 单元测试`）

docs-only 显式跳过（optional 语义允许，不靠空成功伪造绿）；code/unknown 必跑，
hosted `ubuntu-24.04`，`timeout-minutes: 75`：

1. **工具链**：`prepare_boost.sh` 按锁定 SHA256 源码构建 Boost 1.90 `context` 到工作区
   私有前缀（hosted 预装 Boost 版本不同），经 `BOOST_ROOT`/`CMAKE_PREFIX_PATH`/
   `LD_LIBRARY_PATH` 传入后续步骤；
2. **编译**：`cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DNEED_TEST=ON -DNEED_BENCHMARK=ON
   -DNEED_EXAMPLE=ON`（普通 PR 编译全部 examples 与 `coroutine_safety_check` 真实源码检查），
   固定 `JOBS=3`；
3. **自测**：`python3 scripts/test_release_gate.py` +
   `python3 -m unittest discover -s scripts/ci -p 'test_*.py'`；仅当 `safety_plugin_tests != 'false'` 时
   加跑 `scripts/checks/tests`（38 项插件自测）；
4. **smoke 测试集**：`run_test_profile.sh --build-dir "$BUILD_DIR" --profile smoke
   --timeout 120 --require-count 1`（step 10min）：`-L smoke` 选集非空 → ctest 实跑 →
   JUnit 校验注册集=实跑集，skipped/failure/error 一律判红；普通 CI 不自动重试；
5. **必要 focused 测试集**（step 15min，`needs.changes.outputs.focused` 非空才执行）：
   `changes` job 把变更路径经 `changed_files.py` 的 `FOCUSED_MAP`（路径前缀 →
   ctest 测试名正则，覆盖全部 `bbt/**` 与 `tests/**`；任一 CMakeLists.txt 或
   `bbt/`/`tests/` 未覆盖路径、diff 状态非 ok 一律回退 `.` 全量；docs-only 与
   scripts/examples/.github 等不扩大选集给空串）产出 focused 正则，非空时同一
   构建树追加 `run_test_profile.sh --profile focused --regex '<affected>'`，
   同样走注册集=实跑集校验与 fail-closed 判定（issue #427 已关闭，零重试）。

全量单测/integration（含 `Test_reliability`）不在普通 PR 路径执行，由 release.yml
全量 CTest 与本地 `run_test_profile.sh --profile full` 承担（见 §7、§9）。

### 4.1 跨 run 缓存（只影响耗时，不影响判据）

`build-test` 启用跨 run 缓存（ccache 对象与 Boost 源码归档）；`perf-regression` 与 `memcheck` 仅只读复用
已校验的 Boost 源码归档（`actions/cache/restore`，命中后仍走锁定 SHA256 校验，不回写）。`perf-regression`
另在同一 job 内使用局部 `ccache` 让 `head` 复用 `base` 未改动的 TU（无跨 run 对象缓存）：

| 缓存 | path | key | 写入条件 |
|---|---|---|---|
| ccache 编译对象 | `${{ runner.temp }}/ccache` | `ccache-<EPOCH>-linux-gcc<g++ 主版本>-cc<ccache 实际版本>-deps<hashFiles(CMakeLists.txt, scripts/ci/prepare_boost.sh)>-<run_id>-<run_attempt>` | job 成功 |
| Boost 源码归档 | `${{ runner.temp }}/src-cache` | `boost-src-<BOOST_VERSION>-<锁定 SHA256 前 12 位>`（内容寻址，无日期桶） | 仅 `push` |

- **ccache 来源**：hosted 镜像不自带，`build-test` 里 `apt-get install ccache` 装到本次
  临时 runner，只写入该 job；实际版本与 `g++ -dumpversion` 都进 key，工具链换代即换
  前缀（版本只要求可用且 >=4，不钉 apt 包版本）。`max_size=500M`、
  `compression=true`、`compiler_check=content`、`base_dir=$GITHUB_WORKSPACE` 在
  **恢复 ccache 之后**重新固化——缓存归档自带的旧 `ccache.conf` 会覆盖安装时的设置；
  同一处执行 `ccache --zero-stats`，日志里的命中数只反映本次 run。launcher 由安装步骤写入 `$GITHUB_ENV`
  （`CMAKE_CXX_COMPILER_LAUNCHER=ccache`，CMake ≥3.17 只在首次 configure 时读取），
  不写死在编译步骤里：fork PR 该步骤整体跳过，既不装也不启用 ccache，编译走原路径。
- **缓存目录与开关**：`runner.temp` 不能在 job 级 `env` 里取（该位置无 `runner`
  context），`CCACHE_DIR`/`BOOST_SOURCE_CACHE` 由 `build-test` 首个 run 步骤写进
  `$GITHUB_ENV`。同一步显式设置 `CCACHE_DISABLE`（允许时 `0`、禁用时 `1`）：即使
  镜像偶然预装 ccache，禁用态也不会被后续脚本当作 launcher 隐式启用对象缓存。
- **缓存故障只降级**：四个 cache action（ccache/Boost 各一对 restore/save）都是
  `continue-on-error: true`，缓存服务或配额异常只失去复用，不判红；构建、测试与
  Boost 下载后的锁定 SHA256 校验失败仍然阻断。`ccache --show-stats` 同样只作证据，
  读不到不影响结论。
- **key 语义**：restore 前缀保留完整工具链/依赖指纹（不含 run 标识），因此跨天、跨
  push 能命中同指纹条目；key 末尾的 `run_id`/`run_attempt` 只让每次运行能写自己的
  条目，避免"同日不可变 key 导致缓存不再更新"。
- **Boost 源码归档**：只缓存**原始 tar.gz**，且恢复后仍跑与下载相同的锁定 SHA256
  校验，损坏即丢弃、重新下载、重新校验；复制到工作目录后对**副本**再校验同一
  SHA256（解包用的是副本，副本不符即未命中），缓存目录/条目是符号链接时忽略缓存；
  回写/复制失败只告警并退回冷路径，不让构建失败。**不**缓存解包树、prefix、build 树。
- **作用域**：隔离来自 GitHub 原生 ref 作用域（PR 的缓存写在 merge ref，只能被该
  PR 自己的 rerun 恢复；main 读不到任何 PR 条目），key 与 `if` 只决定取哪份/存不存，
  不是安全边界。缓存内容不含任何 secret。fork PR 按既有策略禁用 ccache 对象缓存
  （初始化开关/安装/固化/恢复/保存共用 `github.event.pull_request.head.repo.fork != true` 判定）；
  Boost 源码归档只读复用，仍逐次校验锁定 SHA256。
- **回滚**：回退本次 diff 即恢复原状；`prepare_boost.sh` 在无 `BOOST_SOURCE_CACHE`
  时行为与改动前逐字节等价，远端条目 7 天未访问自然回收。

## 5. 性能回归门禁（`性能回归检查`，required context）

**同 runner 自给自足的 base/head 比较**：同一 hosted job 内顺序 checkout
`perf-src-base`/`perf-src-head`（显式完整 40-hex SHA 校验，零 SHA 拒绝，不用 `HEAD^`
猜测），顺序构建两棵树的 `unified_stress`（**只构建该目标，不跑全量 CTest**），用
**head 的** `scripts/ci_perf_check.py` 分别测量六模块 45s×2threads：

- **base** 无基线测量（`--no-baseline-compare`）：verdict `NO_COMPARABLE_BASELINE`，
  exit 0——**只作 runner 临时基线，不是 PASS 声明**；任一模块测不干净
  （timeout/crash/zero ops/errors>0/缺字段）base 即 `exit 2`；
- **head** 以 base 报告为基线 + `--strict-comparable --gate-enabled` 严格比较：
  `PASS`/`WARN` → exit 0（WARN 走 `::warning::` 注解，不伪装 PASS）；
  `FAIL`/`METRIC_INVALID` → exit 2；**任一模块 `NO_COMPARABLE_BASELINE`** → exit 2；
  缺基线、缺模块、环境指纹不一致、`errors>0`、zero ops、NaN/inf 一律 `exit 2`——
  **缺证据不得置绿**。

**判定阈值（ADR D6）**：

| 模块 | WARN | FAIL（--gate-enabled） |
|---|---|---|
| 普通模块 | 退化 ≥10% | 退化 ≥20% |
| cocond | 退化 ≥30% | 退化 ≥40% |

CoCond 放宽原因：其 ops 由 frame/timeout 定时器节拍驱动，对调度抖动和 runner 时钟噪声
天然敏感，10% 会大量误报。

**信任边界**：job `permissions: contents: read`；顶层 `permissions: {}`；无
secret/OIDC/写权限/`pull_request_target`/`workflow_dispatch`/self-hosted；远程 `uses`
完整 40-hex SHA pin；`persist-credentials: false`；只 `pull_request`/`push` 事件；基线
仅 runner 临时：不读写 `tests/baselines/`，不动 `perf-baseline` 分支或发布门禁；
workflow 不写仓库变量。性能检查的结果进汇聚（见 §3）。

**同仓 PR 的单次豁免**：仅当普通 PR 的分类为 `code` 且 `perf=true` 时，有权管理
仓库 Actions 变量的维护者可以设置非敏感变量 `BBT_CI_PERF_WAIVER`，格式为
`PR_NUMBER BASE_SHA HEAD_SHA REASON`。填两个完整的 40 位小写 SHA，以及单行、非空的
原因（建议附证据链接）；同一时间只批准一组比较。PR 编号、base 和 head 必须与
本次 PR 事件完全一致，任何一个变更后即不再适用。

设置后须让该 PR 产生一轮新的 PR CI（例如重新打开同一 PR）；`workflow_dispatch`
或仅重跑失败的 job 不用于申请豁免。命中时「变更类型检测」会记录 PR、两个 SHA 和
理由，性能 job 显示 `skipped` 而非性能通过。删除变量可撤销，须在新的 PR CI 中核对
已恢复检测；变量缺失、格式非法或版本不匹配均走默认检测。此机制不适用于 fork、
分类未知、`main` push 或发布；不会跳过编译、单测和文档检查。

PR 仍运行候选分支的 workflow；改变 workflow 或豁免脚本本身的 PR 必须独立审查，
仓库变量不是对可修改 workflow 者的额外权限隔离。

**设计边界**：同 runner 短测只覆盖 base↔head 同机相对退化，**不是** server3 长期
基线；跨机/长期趋势由 `record_baseline.py` + `perf-baseline` 分支承担（发布 Gate 写入）。

**subject/base 绑定**：PR = `head.sha`/`base.sha`（真实 head，不冒充 merge commit）；
push main = `github.sha`/`event.before`。报告用 `--commit-sha` 绑定各自源码完整 SHA。

**故障分类**：runner/环境故障看 `编译 & 单元测试` 是否同挂与报告 reason 键；harness
故障 = `METRIC_INVALID`（指标缺失/进程崩溃）；代码性能回退 = 指纹一致下的 WARN/FAIL
delta。三者不混算。

## 6. 内存检测（memcheck.yml）

独立于 ci.yml：每周五 17:30（UTC+8）定时 + `workflow_dispatch`。单 job
（build + memcheck）共享同一工作区，跑在 hosted `ubuntu-24.04`（原专用 `arc-s4-memcheck`
runner 连续排队 24h 超时取消，已迁回 hosted），`timeout-minutes: 120`。

步骤：

0. 安装 `valgrind`、`libc6-dbg`、`ccache`、`ninja-build`，并只读恢复已校验的 Boost 1.90 源码归档、
   用 `scripts/ci/prepare_boost.sh` 构建 Boost 1.90 `context` 前缀（导出 `BBT_BOOST_INCLUDE_ROOT`）；
1. `python3 scripts/ci/run_memcheck.py --check-env` — 环境前置校验（fail-closed；
   缺 valgrind/loader 符号/Boost 1.90 直接失败）；
2. `scripts/ci/build_memcheck_target.sh` — 只构建 `mem_check_test`
   （`NEED_VALGRIND=ON`，RelWithDebInfo）；
3. `python3 scripts/ci/run_memcheck.py --binary … --report-dir tests/ci-reports/memcheck
   --timeout 1800` — 运行并判定；
4. 上传 `memcheck-report` artifact（日志 + summary.json/md，`if: always()`）。

前置校验与判定步骤各自先执行 `ulimit -n 65536`（Valgrind 3.22 在 Docker 默认超大
`RLIMIT_NOFILE` 下无法启动），且 `set -o pipefail` 防 `| tee` 吞退出码。

**判定口径（fail-closed，不用抑制文件）**：缺工具、缺/空日志、`Fatal`、崩溃（信号）、
超时、无 `ERROR SUMMARY`、`definitely lost != 0`、`indirectly lost != 0`、缺完成标记、
完成标记重复/冲突、必需计数缺失或不符，一律 FAIL 且退出码非 0。完成标记必须是唯一
一条 `BBT_MEMCHECK_DONE`，七个必需计数固定期望（与 `mem_check_test.cc` 打印一致）：

```text
inner=10000/10000  lock=4000/4000  chan_read=500000/500000
writer_done=50/50  failures=0/0    runtime_drained=1/1
stack_pool_drained=1/1
```

`possibly lost`/`still reachable` 原样记录但不作门禁。**不得**用 suppression 把
`definitely/indirectly lost` 静默过滤修绿。

**NEED_VALGRIND（协程栈登记）**：`NEED_VALGRIND=ON` 时 `Stack` 构造把可用栈区间登记
给 Valgrind（消除 boost.context 切换误报）；默认生产构建 OFF，找不到
`valgrind/valgrind.h` 时 CMake `FATAL_ERROR`。登记只消除 stack-switch 警告，**不等同**
泄漏判定已修复；历史观测的 lost 计数未经同负载对照前不得认定为全误报。

## 7. 发布 Gate（release.yml）

唯一发布入口，`workflow_dispatch` + Environment 审核；`gate` job 跑在 `arc-s4`，
`timeout-minutes: 1500`（默认 1h 压测，可经 `soak_seconds` 提到 24h）。完整流程：

1. `scripts/test_release_gate.py` 发布工具自测；
2. `scripts/release_gate.py validate`：版本格式/tag 尚不存在/source_sha 为当前 main
   HEAD、该 SHA 的 `ci.yml` main push run 汇聚 `result` job success，且 `编译 & 单元测试`
   与 `性能回归检查` 两个 context 均为 success 或经验证的预期 skipped（预期跳过
   只发生在 docs-only/perf=false 的 main push，由 fail-closed 的 result job 认证；
   缺失/failure/cancelled 一律拒绝）；
3. perf-baseline 分支可达性预检（缺失提前失败，不跳过 Gate）；
4. Release 构建（`-DNEED_TEST=ON -DNEED_BENCHMARK=ON -DNEED_EXAMPLE=ON`）；
5. 全量 CTest（step 15min，`ctest --timeout 60`）；
6. **真实客户端验收**：`scripts/acceptance_real_clients.py` 驱动 `echo_server` 与
   `co_with_hiredis`（Redis 不可用必须失败，不走 skip）；
7. **性能发布 Gate**：`ci_perf_check.py --gate-enabled` → 报告六模块齐全、verdict ∈
   {PASS, WARN}、每模块 status ∈ {PASS, WARN} 且 `errors==0`、commit 绑定 source_sha；
8. 并行疲劳压测：`run_parallel_stress.sh "$SOAK_SECONDS" 2`（六模块独立进程，
   计划时长后 TERM 120s + 30s 兜底，必须产出非空 summary.txt）；
9. Gate 通过后 `record_baseline.py record` 记录正式基线（任一模块
   no_data/超时/指标无效拒绝落盘）+ `trend` 趋势检查（连续小幅退化仅告警，须建专项
   Issue）+ 推送 `perf-baseline` 分支（每机器目录裁剪至最近 20 份）；
10. `publish` job（独立 runner + `release-rc`/`release-stable` Environment 审核）经
    `release_gate.py publish` 创建不可移动 tag 与 Release；任一 Gate 失败不创建
    tag/Release，已创建 tag 不移动不删除。

`gate` job `permissions: contents: write`（仅用于推送 `perf-baseline` 基线）；发布
凭据（`v*` tag deploy key，secret `RELEASE_TAG_SSH_KEY`）只在 publish job 使用。

## 8. 并发、安全与 fork 边界

- 普通 CI concurrency：push/main group 含 `run_id` → 逐提交独立、互不取消（保住每个
  SHA 的 main 结果供 release_gate 按 head_sha 读取）；PR group 用 `github.ref` → 只
  取消同一 PR 的旧 run。release group `release` 不取消。docs-check 取消同 PR 旧 run。
- 全部普通 job 固定 hosted `ubuntu-24.04`（不用浮动 `ubuntu-latest`）；ARC 只留给发布 Gate（`arc-s4`）；`memcheck.yml` 已迁回 hosted `ubuntu-24.04`。
- 远程 `uses` 全部完整 40-hex SHA pin；`persist-credentials: false`；顶层
  `permissions: {}`（ci）/最小读权限（memcheck、release）。
- 仓库公开：fork PR 执行的是 PR head 里的 workflow 文件，YAML `if`/paths 挡不住被
  替换的 workflow。硬闸门是 Actions `approval_policy=all_external_contributors`
  （外部贡献者的 fork workflow 默认不跑，须人工批准）；该策略不构成准入或隔离保证
  （有写权限者批准后仍会执行未审查的 workflow）。受支持的贡献路径是同仓分支 PR。
- 缓存作用域（`build-test` 的 ccache 对象与 Boost 源码归档）由 merge ref 决定：PR
  的条目只能被本 PR rerun 恢复，main 只能读 main scope，因此 PR 源码不会被当作生产
  可信输入；key 前缀/`if` 不构成隔离。缓存只存编译对象与已校验源码归档，不含 secret、
  build 树或安装 prefix。
- 顶层 `permissions` 收紧、无 `secrets: inherit`/OIDC/`id-token`；`result`（`CI/result`）
  是唯一汇聚 check（fail-closed），远端 required 集合以 ruleset 实时回读为准
  （2026-10-30 快照仍为 `编译 & 单元测试` + `性能回归检查` 两个 context；docs-only/
  perf=false 产生的预期 skipped 由 GitHub 视为满足 required）。

## 9. 本地复现与离线验证

```bash
# 构建（Release，与 CI 同参数；新 configure 加 ccache；本地构建并发与排队按 AGENTS.md：固定 2，经 flock 队列）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNEED_TEST=ON -DNEED_BENCHMARK=ON -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
flock /tmp/bbt-build.lock cmake --build build --parallel 2
# 与 CI 同口径跑全量 smoke（注册集=实跑集校验，skipped/failure 判红）
bash scripts/ci/run_test_profile.sh --build-dir build --profile smoke
# 本地 focused：changes 同款映射可用 changed_files.py 在仓库内离线复现；
# 或直接按受影响模块名给 --regex（如 '^coroutine\.chan'）
bash scripts/ci/run_test_profile.sh --build-dir build --profile focused \
  --regex '^coroutine\.chan(_|$)'
# 本地全量回归（单测 + integration，默认排除 live|perf）
bash scripts/ci/run_test_profile.sh --build-dir build --profile full

# CI 脚本与契约自测（仅标准库；结构契约需 PyYAML，缺失显式 SKIP）
python3 scripts/test_release_gate.py
python3 -m unittest discover -s scripts/ci -p 'test_*.py'

# docs-check 本仓自检
python3 -I scripts/ci/check_docs.py --root . --readme-max 200

# 格式检查（需 clang-format 23.1.3：pip install clang-format==23.1.3）
bash scripts/ci/check_format.sh

# 性能冒烟（不比较基线）
python3 scripts/ci_perf_check.py --module=comutex --threads=2 --dur=15 --no-baseline-compare

# 本地两阶段对比（等价 CI base/head 语义）
python3 scripts/ci_perf_check.py --build-dir <base-build> --commit-sha <base-sha> \
  --no-baseline-compare --dur 45 --threads 2 --output /tmp/perf-base.json
python3 scripts/ci_perf_check.py --build-dir <head-build> --commit-sha <head-sha> \
  --baseline /tmp/perf-base.json --strict-comparable --gate-enabled \
  --dur 45 --threads 2 --output /tmp/perf-head.json

# memcheck（需本机有 valgrind 与 valgrind/valgrind.h）
ulimit -n 65536
python3 scripts/ci/run_memcheck.py --check-env
BBT_VALGRIND_INCLUDE=/path/to/valgrind-include \
  bash scripts/ci/build_memcheck_target.sh "$PWD"
python3 scripts/ci/run_memcheck.py \
  --binary build-memcheck/bin/benchmarks/mem_check_test \
  --report-dir tests/ci-reports/memcheck --timeout 1800

# 基线/趋势（正式语义仅发布 Gate 用；本地试验输出到别处）
python3 scripts/record_baseline.py record --threads=2 --dur=60 --quick
python3 scripts/record_baseline.py trend
```

压测与冒烟 harness：`python3 scripts/ci/run_smoke.py --build-dir build-ci-smoke`、
`python3 scripts/ci/run_soak.py --build-dir build-soak`（先构建 `unified_stress`）；
并行压测 `INTERVAL=60 bash scripts/run_parallel_stress.sh 3600 2`。报告落
`tests/reports/`（不入仓）；`run_parallel_stress.sh` 汇总要求六模块 `ops_total>0`、
`errors=0`、达计划时长，任一无效判 FAIL。

## 10. 文档导出（docs.yml）

公开头文件的 Doxygen 注释每次 main 上的 `CI` 成功后自动导出两份文档，一次 Doxygen 解析、两种读者：

| 产物 | 读者 | 位置 |
|---|---|---|
| HTML（Doxygen Awesome 主题 + 类图） | 人 | GitHub Pages 根 |
| 分层 Markdown：`index.md`（L0）→ `modules/<m>.md`（L1）→ `symbols/<s>.md`（L2）→ 源码 `文件:行号`（L3） | AI，渐进式披露：读到够用就停 | Pages 的 `/ai/`，同时是 artifact `ai-docs`（保留 30 天） |

- **触发**：`workflow_run`（`CI` 在 main 的 push 上成功后）无条件构建并发布 Pages，避免多提交 push 仅查 `HEAD^..HEAD` 漏发，也保证前次发布失败后可由后续成功 CI 补发；相关 PR（顶部 `paths` 过滤：`bbt/**`、`scripts/docs/**`、`.github/workflows/docs.yml`）与 `workflow_dispatch` 只构建，不发布。`workflow_run` 用默认分支上的 `docs.yml`，所以该文件合入 main 后才生效。
- **入口**：本地与 CI 同一个 `scripts/docs/build_docs.sh`（需 `doxygen`、`dot`；输出默认在已忽略的 `build-docs/`）。`DOXYGEN_AWESOME_CSS` 指向主题 css，缺省回落到 Doxygen 默认样式。
- **版本固定**：Doxygen 用官方预编译包并校验 sha256，主题固定到 tag 对应的 commit；不用 runner 自带版本，因为不同版本的 XML 输出不同。
- **缺注释**：Doxygen 告警当前只报告（job 摘要含说明覆盖率与告警数），不阻断；设 `DOCS_WERROR=1` 即变为门禁。
- **AI 版自检**：`export_ai_docs.py` 导出后检查断链、绝对路径、重复符号页，任一失败则导出失败。
- **范围**：`scripts/docs/Doxyfile` 只收 `bbt/coroutine` 与 `bbt/pollevent` 的公开头文件，排除 `detail/`、无锁容器与 debug。
- **前置**：仓库 Settings → Pages → Source 选 “GitHub Actions”，否则发布 job 失败。

## 11. 参考

| 文档 | 说明 |
|---|---|
| `.github/workflows/ci.yml` | 普通 CI workflow 权威定义（唯一汇聚 check：`CI/result`；远端 required 以 ruleset 回读为准） |
| `.github/workflows/release.yml` | 发布 Gate 权威定义 |
| `.github/workflows/memcheck.yml` | 内存检测权威定义 |
| `.github/workflows/docs.yml` | API 文档导出权威定义 |
| `.github/workflows/ci.yml 的 docs-check job` | 文档快速反馈权威定义 |
| `docs/guides/development.md` | 开发、验证阶梯与发布流程真源 |
| `docs/guides/performance.md` | 性能分析与测量协议 |
| [测试与验收](testing.md#真实客户端验收) | 真实客户端验收场景 |
| `docs/conventions.md` | §10 CI 骨架约定 |
| `scripts/run_parallel_stress.sh` | 六模块并行压测 |
| `scripts/run_fatigue.py` | 串行疲劳测试运行器 |
