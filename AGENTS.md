# AGENTS.md — bbtools-coroutine

## 工程定位与独有边界

基于 `boost.context` 的有栈 C++ 协程库，Linux 为主平台，Windows x64（MSVC，默认 `STATIC`）支持核心调度、并发原语、定时器与显式 socket I/O-wait（不含透明 Winsock Hook 与非 socket 通用句柄，见 `docs/guides/windows-support.md`）。负责协程调度、并发原语、等待/唤醒/取消竞争、Linux Hook 与运行时对象寿命；不承载业务逻辑、网络协议与跨机器语义（属 `infra` / `framework`）。

- **顶层目录**：`bbt/`、`tests/`、`examples/`、`benchmarks/`、`docs/`、`scripts/`、`.github/`、`debug/`（`NEED_DEBUG` 调试程序）、`third-party/`（只固定公共规范 submodule，不放本仓实现或运行产物）；不新增顶层目录。
- **运行时契约**：`docs/architecture/core-runtime-contract.md` 是唯一契约真源，记录目标契约（不等于当前实现）；实现与契约冲突时显式记录并补回归，不默默改写契约。
- **Co-only 应用入口**：应用、常规示例、`stack_budget` 工具与 runtime 聚焦测试的入口规则以 `docs/conventions.md` §7 为唯一真源，本文不复制。
- **性能优化与上游集成**：性能优化按 `docs/guides/performance.md` 的基线准备、指标口径与快速抽查入口执行（perf 基线见 `perf-baseline` 分支），抽查不替代功能验证与发布 Gate，缺数据、超时或错误如实报告、不自动补采或扩大测试。core 固定版本后的集成验证按 `docs/guides/development.md` 验证阶梯复验；infra 消费形态未实现前不声称已联调。

## 规范与真源入口

新 clone / worktree 先运行 `git submodule update --init --recursive`。优先级：**用户最新明确指令 > 本文与本仓 `docs/` > `third-party/bbtools-pub`**（冲突时以本仓为准并在交付中报告差异；单仓特例写回本仓）。

- **家族公共真源**：根路由 `third-party/bbtools-pub/README.md`；协作、主干可逆边界、提交规范、自驱独立审查与仓库卫生见 `third-party/bbtools-pub/docs/collaboration.md`；家族 C++ 约定见 `third-party/bbtools-pub/docs/cpp/`。

| 任务 | 本仓真源 |
|---|---|
| 运行时契约与术语 | `docs/architecture/core-runtime-contract.md`、`docs/guides/glossary.md`；跨仓架构基调见 `bbt-framework` 仓 `docs/architecture/distributed-framework-baseline.md` |
| 编码、文档约定与格式 | `docs/conventions.md`（含 §8 文档分类与维护）、`.clang-format`、`.editorconfig` |
| 写调用代码、示例与检查 | [调用手册](docs/guides/api-reference.md)、[examples/README.md](examples/README.md)、`docs/guides/safety-check.md`、`docs/guides/stack-budget.md` |
| 为已提交的 C++ 或 CMake 改动选测 | 先看 `third-party/bbtools-pub/docs/cpp/build-and-test.md` 的「用改动影响简报选测」。简报不展开本仓的 `bbt_unit_test`，须核对 `tests/CMakeLists.txt` 中的注册，再按 `docs/guides/testing.md` 执行。 |
| 测试、开发、CI 与性能 | `docs/guides/testing.md`、`docs/guides/development.md`、`docs/guides/ci.md`、`docs/guides/performance.md`、`docs/guides/windows-support.md`（PR required checks：`编译 & 单元测试`、`性能回归检查`；独立 Windows CI：`windows-smoke.yml`） |
| 本地 Git 门禁 | `.config/lint.toml`、`.config/bbt-git-hooks`（规则说明见 `third-party/bbtools-pub/tools/git-hooks/README.md`） |

## 常驻硬护栏

1. 非 `main` 功能分支内围绕明确任务的开发、测试、自驱独立审查、仓内既定门禁、`commit`、`push` 与开 PR 自主推进；**绝不直推 `main`、不自行合并或发布**（Merge 由用户审核或明确批准）。
2. 不覆盖他人已有未提交改动、不强制推送、不修改 `.env` 或泄露凭据、不终止他人进程。
3. 本地构建并发固定 `flock /tmp/bbt-build.lock cmake --build <dir> --parallel 2`（开启 ccache），测试 `ctest -j1`；禁止无参并行构建；提交前跑 `bash scripts/ci/check_format.sh --staged`。
4. 其余家族拓扑、提交格式（Author 固定本机 `yqm-307`）、自驱独立审查触发范围（含本文件、公共契约与并发/寿命路径）及仓库卫生，一律遵循 `third-party/bbtools-pub/docs/collaboration.md`。
