# Windows 平台支持指南（MSVC x64）

本文档记录 `bbtools-coroutine` 在 Windows x64 平台的受支持工具链、构建与测试方法、已验证的功能范围、默认配置差异及已知限制。迁移设计与分阶段验收流水见 [Windows 平台支持计划](../plans/windows-platform-support.md)（关联 [Issue #488](https://github.com/yqm-307/bbtools-coroutine/issues/488)）。

## 受支持工具链

| 环境 | 操作系统 / Runner | 编译器 / 工具集 | 依赖与构建工具 | 验证状态 |
| --- | --- | --- | --- | --- |
| CI 主验证 | `windows-2025` (x64) | Visual Studio 18（MSVC 工具集 `14.52.37025`，`cl 19.52.37032.0`） | Boost `1.90.0`（仅 `context`，SHA256 锁定）、CMake `4.5.0` + Ninja | [Windows Smoke](../../.github/workflows/windows-smoke.yml) 实跑通过 |
| 本地开发验证 | Windows x64 | VS 2022 Build Tools / MSVC `19.44` | Boost `1.90.0`（仅 `context`）、CMake + Ninja | 本地实跑验证（见 PR #492） |

> 未覆盖 MinGW-w64、`clang-cl`、Windows ARM64 与 32 位 x86，也不承诺兼容低于 `1.90.0` 的 Boost。项目配置 `cmake_minimum_required` 为 `3.16`，但下文测试命令使用 `ctest --test-dir`（3.20 引入）与 `--no-tests=error`（3.17 引入），运行完整构建与测试命令需 **CMake/CTest ≥ 3.20**。

## 依赖准备与构建

### 1. 构建锁定版 Boost 1.90.0（`context`）

在已激活 x64 Developer Command Prompt（`VsDevCmd.bat -arch=x64 -host_arch=x64`）的 PowerShell 中运行 [`scripts/ci/prepare_boost.ps1`](../../scripts/ci/prepare_boost.ps1)：

```powershell
.\scripts\ci\prepare_boost.ps1 -Prefix C:\boost-1.90.0-prefix -Jobs 4
```

脚本约定（与 Linux [`scripts/ci/prepare_boost.sh`](../../scripts/ci/prepare_boost.sh) 同源）：
- 锁定版本 `1.90.0`，SHA256 `5e93d582aff26868d581a52ae78c7d8edf3f3064742c6e77901a1f18a437eea9`，仅编译 `context` 组件。
- 显式传入 `cxxflags="/EHs /EHc- /GL-"`（满足 Boost.Context x64 汇编与异常模型要求）；默认 `variant=release,debug`，目标 `Prefix` 已存在或父路径含重解析点时 fail-closed 拒绝覆盖。
- 可通过环境变量 `BOOST_SOURCE_CACHE` 复用原始源码归档缓存（命中后仍强制校验 SHA256）。

### 2. 配置、编译与运行测试

需要 CMake/CTest ≥ 3.20（若使用旧版 CTest，可改在 `build-win` 目录内去掉 `--test-dir` 与 `--no-tests=error` 执行）：

```powershell
cmake -S . -B build-win -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DNEED_TEST=ON -DNEED_BENCHMARK=OFF -DNEED_EXAMPLE=OFF `
  -DBOOST_ROOT=C:\boost-1.90.0-prefix `
  -DCMAKE_PREFIX_PATH=C:\boost-1.90.0-prefix `
  -DBoost_USE_STATIC_LIBS=ON `
  -DBoost_USE_MULTITHREADED=ON `
  -DBoost_USE_STATIC_RUNTIME=OFF

cmake --build build-win --parallel 2
ctest --test-dir build-win -j1 --timeout 30 --output-on-failure --no-tests=error
```

构建时 `CMakeLists.txt` 会自动为 MSVC 启用以下选项：
- 编译选项：`/W3 /Zc:__cplusplus /EHs /EHc- /GL- /GT /utf-8`（其中 `/GT` 开启纤程安全 TLS，防止跨 `jump_fcontext` 迁移后复用旧线程缓存的 TLS 基址）。
- 预处理器宏：`WIN32_LEAN_AND_MEAN`、`NOMINMAX`、`_WIN32_WINNT=0x0A00`；`tests/` 下附加 `BOOST_ALL_NO_LIB`（测试内嵌 `boost/test/included/unit_test.hpp`，规避 auto-link）。
- 链接形态与系统库：Windows 默认构建静态库 `bbt_coroutine`（`STATIC`），链接 `ws2_32`，不链 `${CMAKE_DL_LIBS}`，排除 `Hook.cc`。

## Windows 默认值与实现差异

- **默认协程栈大小**：`GlobalConfig::m_cfg_stack_size` 在 `_WIN32`（与 `BBT_TSAN_ENABLED`）下默认为 **`64 KiB`**（`64 * 1024`），Linux 默认仍为 `12 KiB`（Win64 下 `12 KiB` 在异常展开路径会触发栈溢出 `0xC0000005`）。注意 [`SyntaxMacro.hpp`](../../bbt/coroutine/syntax/SyntaxMacro.hpp) 文件头注释仍以 Linux 默认 `12 KiB` 说明。
- **锁与计数闩锁**：`Mutex` 使用 `std::recursive_mutex`（保持递归语义），`Spinlock` 使用 `std::atomic_flag` + `_mm_pause()`，`CountDownLatch` 统一为 `std::mutex` + `std::condition_variable`（单调时钟 `wait_for`）。
- **栈内存与保护页**：`Stack.cc` 使用 `GetSystemInfo`、`VirtualAlloc`、`VirtualProtect`（`PAGE_NOACCESS`）与 `VirtualFree(MEM_RELEASE)`，避免堆页共置误伤。
- **TLS 退出统计折叠**：`RuntimeStats.cc` 使用 `FlsAlloc` / `FlsGetValue` / `FlsSetValue`（`WINAPI` 回调复用 `FoldShardOnExit`）。
- **Socket I/O-wait 与 64 位句柄**：`evutil_socket_t` 在 Windows 扩宽为 `std::intptr_t`（64 位 `Win64`）；`pollevent/Event` 采用 `WSADuplicateSocketW` / `WSASocketW` 复制隔离 + `WSAPoll` 就绪等待器，避免修改用户 socket 阻塞模式或绑定内核 IOCP。
- **协程睡眠与原生睡眠**：`bbtco_sleep(ms)` 已与 Linux `Hook_Sleep` 解耦为跨平台 `CoSleepMs`；`CoPollEvent.cc` 的非 Hook 睡眠在 Windows 使用 `std::this_thread::sleep_for`。
- **Release `/DNDEBUG` 断言**：依赖副作用的测试断言必须使用 `BOOST_VERIFY` 而非 `BOOST_ASSERT`（阶段 4 已修复 `Test_chan.cc` 与 `Test_co_rwmutex.cc` 中在 `/DNDEBUG` 下被编译掉的副作用调用）。

## 已验证功能范围

[`.github/workflows/windows-smoke.yml`](../../.github/workflows/windows-smoke.yml) 在 `windows-2025` 上执行以下验证（分阶段 PR、合并 SHA 与单次 CI 运行记录统一见 [Windows 平台支持计划](../plans/windows-platform-support.md) 及对应 PR）：

- **CI 优化与路径过滤**：[`.github/workflows/windows-smoke.yml`](../../.github/workflows/windows-smoke.yml) 在 `pull_request` / `push` 上仅对 `bbt/**`、`tests/**`、`CMakeLists.txt`、`cmake/**`、`scripts/ci/prepare_boost.ps1` 及自身触发（排除纯 Linux `Hook.*`、`Test_hook*`、`Test_dns_lifecycle.cc`、`tests/pollevent/**`），并显式传入 `-Variant release` 构建 Boost（不改变脚本本地默认 `release,debug`），各内联冒烟统一使用 `/MD`。
- **基础与后端冒烟**：`core_win_smoke.exe`（core 锁/宏语义）、`Stack.cc` 保护页 SEH 冒烟与 `pollevent_win_smoke.exe`（TCP/UDP loopback socket、timer、trigger、`CancelListen` 与 `WSADuplicateSocketW` 隔离，Windows 暂未注册 `pollevent.*` CTest，保留为唯一覆盖）。原重复的 `Test_countdown_latch` 手写步骤、`RuntimeStats`/`CoPollEvent`/`CoPoller` 独立编译探针与 `fcontext_smoke` 已由阶段 4 CMake+CTest 矩阵承接。
- **Windows `ctest` 跨平台矩阵**：共 88 项（`core.*` 1 项 + `coroutine.*` 87 项，不含 `pollevent.*`），覆盖调度器、work stealing、多尺寸栈、异常收口、取消、定时器、`Chan`/`CoSelect`、`CoMutex`/`CoRWMutex`/`CoCond`/`CoSignal`、`CoPool`、对象身份、运行时基础统计（`coroutine.runtime_base_stats`）、`coroutine.eventloop_backend`、`coroutine.copoller_deferred_owner`、`coroutine.io_executor`、`coroutine.reliability` 与跨平台 `processer_driver` 模式。

## 已知限制与边界

1. **无透明全局 Winsock / CRT Hook**：Windows 不提供 `dlsym(RTLD_NEXT)`，构建中排除 `Hook.cc`；Linux 专属 Hook 测试（`Test_hook*`、`Test_dns_lifecycle` 等）仅在 Linux 启用。
2. **仅承诺 Socket 与定时器 I/O-wait**：`pollevent/Event` Windows 后端仅支持 `AF_INET` / `AF_INET6` 的 TCP/UDP socket 与定时器等待，暂不支持普通磁盘文件、匿名管道或命名管道等非 socket 通用句柄。
3. **默认静态库（`STATIC`）**：首期未提供 `BBT_CO_API` 动态库导入导出宏，Windows 默认产出 `.lib` 静态库（显式开启 `SHARED` 会配置报错；Linux 保持 `SHARED`）。
4. **Windows 系统定时器粒度**：Windows 默认系统时钟 tick 约 `15.625ms`，短时 `sleep_for(1ms)` / `bbtco_sleep(1)` 实际唤醒耗时高于 Linux（`Test_ready_wakeup.cc` 在 `_WIN32` 下使用 `3000ms` 预算，Linux 保持 `250ms`）。
5. **Win32 宏冲突隔离**：`EventBase.hpp` 与 `ICoroutine.hpp` 对 Win32 宏名 `CreateEvent` / `Yield` 使用局部 `#undef` 防护；业务代码在 Windows 侧包含 Win32 头时仍建议定义 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`。
6. **未并入 `ci.yml` required checks**：当前 Windows 验证通过独立 workflow [`.github/workflows/windows-smoke.yml`](../../.github/workflows/windows-smoke.yml) 执行，未修改 `.github/workflows/ci.yml` 的 `ubuntu-24.04` / `result` 静态契约（`main` required checks 仍仅包含 `编译 & 单元测试` 与 `性能回归检查`）。
7. **仅 Linux 可用的测试与诊断**：见 [`tests/CMakeLists.txt`](../../tests/CMakeLists.txt) 中 `if(CMAKE_SYSTEM_NAME STREQUAL "Linux")` 守卫：
   - Hook / DNS：`Test_hook`、`Test_hook_contract`、`Test_hook_blocking_fd`、`Test_hook_timeout_flags`、`Test_hook_error_matrix`、`Test_hook_fd_epoch`、`Test_hook_fd_epoch_multi`、`Test_dns_lifecycle`
   - ELF interpose / `fork()` / DSO / 独立进程入口：`Test_event_constructor_rollback`、`Test_runtime_oom`、`Runtime_main_child_*` / `Test_runtime_main`、`Test_scheduler_scaling`、`Test_scheduler_scaling_failures`、`Test_scheduler_start_modes`、`Test_coeventvalue_dso`、`Test_processer_driver_probe`（`self_detach` / `tick_sequence`）
   - 其他 Linux 守卫测试：`Test_eventloop`、`Test_event_callback_registry_lifetime`、`Test_event_round`、`Test_coroutine_stack`、`Test_poller`、`Test_eventloop_boundary`、`Test_copollevent_state`、`Test_eventloop_contract`、`Test_coevent`、`Test_combined_wait`、`Test_crash_diag`、`Test_sync_wait_regist_fail`、`Test_diagnostic_wait_oom`、`Test_stringent_debug`
   - 编译器限定静态工具测试：`coroutine.stack_budget_static`（仅 Linux x86_64 + GCC `15.2.x`）
