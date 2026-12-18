# 检查协程调用与生命周期

`bbt_co_await` 是空标记，不检查运行环境。`bbtco` 插件根据真实调用目标检查哪里可能挂起，以及挂起和独立任务带来的生命周期风险。检查发生在开发期，不是构建或运行协程库的前置条件。运行时行为见[调用手册](api-reference.md#bbt_co_async--bbt_co_await)。

## 准备匹配的版本

需要 Python 3.11+、可信的 `clangd`（已验证 23.1.0）；下面的构建示例使用 C++17、CMake 和 Ninja。在独立的可信协程库检出中，先固定包含本指南的修订，再初始化依赖。`CHECK_HOME` 必须是扫描根之外的绝对路径，且不经过符号链接。

```sh
# 在已经审查过的协程库检出中执行；不要在被扫项目里发现或执行工具。
git submodule update --init --recursive
TOOLKIT=third-party/bbtools-pub/third-party/bbt-agent-toolkit
mkdir -p "$CHECK_HOME/toolkit" "$CHECK_HOME/coroutine"
git -C "$TOOLKIT" archive HEAD tools/lint | tar -x -C "$CHECK_HOME/toolkit"
git archive HEAD scripts/checks/plugin.py scripts/checks/plugin.json | tar -x -C "$CHECK_HOME/coroutine"
export BBT_CHECK="$CHECK_HOME/toolkit/tools/lint/bbt_check.py"
export BBTCO_PLUGIN="$CHECK_HOME/coroutine/scripts/checks/plugin.json"
```

工具用协程库固定的 toolkit 版本，插件和 `bbt/` 头用同一协程库修订。扫描根须直接包含该版本的 `bbt/coroutine/`，并且编译数据库里的包含路径确实使用这份头。插件检查固定头的路径和摘要；如果依赖仅位于 `third-party/` 或系统安装目录，当前清单不能直接用于那个项目根。不要用符号链接或按扫描代码重算摘要来规避校验。

## 检查一个目标

以本库示例为例，在协程仓根运行（CMake 的 Boost 1.90 `context` 查找方式见[调用手册](api-reference.md)）。

```sh
cmake -S . -B build-safety -G Ninja -DNEED_EXAMPLE=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 -IB "$BBT_CHECK" --root "$PWD" --cdb "$PWD/build-safety/compile_commands.json" \
  --tu examples/async/main.cc --plugin "$BBTCO_PLUGIN" --lang zh
```

不指定 `--check` 时运行通用和协程规则；要缩小范围，可传 `--check A02 --check B01`，分别检查挂起调用漏标和容器旧借用。多个编译单元重复传 `--tu`，路径相对扫描根。默认显示文本诊断，`--format json` 可读结构化证据。

| 退出码 | 含义 |
|---|---|
| `0` | 所选检查完成；可有警告 |
| `1` | 覆盖完整，但有契约错误 |
| `2` | 检查不完整，例如插件或编译命令缺失；优先于 `1`，已有发现仍会显示 |

严格模式是默认行为。逐步接入时可加 `--advisory`，把契约错误降为警告，不放过缺失输入或覆盖缺口。不用命中数代替退出码。

## 让构建目标按检查结果放行

在一个空白目录试用时，从上面同一个可信协程库检出复制 `bbt/` 到项目根。以下是**消费方自选**的 CMake 接入，不改协程库、CI 或 Git hooks。这里用对象库验证构建依赖，**不要链接或执行此故意保留旧借用的样例**。

`local_api.hpp`：

```cpp
#pragma once
#include <bbt/coroutine/syntax/Async.hpp>
inline int read_value() { return 7; }
```

`main.cc`：

```cpp
#include "local_api.hpp"
#include <vector>

int old_borrow() {
    std::vector<int> values{1};
    auto& old = values[0];
    values.push_back(2);
    return old;
}

bbt_co_async int caller() { return read_value(); }
```

`CMakeLists.txt`：

```cmake
cmake_minimum_required(VERSION 3.16)
project(safety_example LANGUAGES CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
set(BBT_CHECK "" CACHE FILEPATH "Trusted bbt_check.py outside the source tree")
set(BBTCO_PLUGIN "" CACHE FILEPATH "Matching trusted plugin.json outside the source tree")

add_library(sample OBJECT main.cc)
target_compile_features(sample PRIVATE cxx_std_17)
target_include_directories(sample PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
add_custom_target(sample_safety
    COMMAND "${Python3_EXECUTABLE}" -IB "${BBT_CHECK}"
        --root "${CMAKE_CURRENT_SOURCE_DIR}"
        --cdb "${CMAKE_BINARY_DIR}/compile_commands.json"
        --tu main.cc --plugin "${BBTCO_PLUGIN}"
        --check A02 --check B01 --lang zh
    VERBATIM)
add_dependencies(sample sample_safety)
```

```sh
cmake -S . -B build -G Ninja -DBBT_CHECK="$BBT_CHECK" -DBBTCO_PLUGIN="$BBTCO_PLUGIN"
cmake --build build --target sample
```

`sample_safety` 不产出缓存文件，构建 `sample` 时会再跑一次。上面的 `B01` 警告不阻断构建。只在 `local_api.hpp` 给 `read_value` 加上 `bbt_co_async`，再构建会因 `A02` 失败；在 `caller` 的 `read_value()` 调用前加 `bbt_co_await`，构建恢复，`B01` 警告仍在。移走编译数据库也会阻断；恢复数据库或重新配置后再构建。

要只提示，在检查命令上加 `--advisory`，但缺口仍会阻断。要撤销构建约束，移除此目标依赖；要回退语法，必须一起恢复匹配的协程库、插件及调用写法，不能只替换其中一个。

## 处理诊断与覆盖缺口

- `A01`、`A02`：普通调用者缺声明，或可能挂起的调用缺标记。沿证据里的调用链检查挂起来源。
- `A04`、`A05`：声明与定义不一致，或重写突破同步接口。一起检查接口和调用者。
- `A03`、`A06`：有证据表明标记多余。`A07` 是证据缺口，不代表同步；即使没单独选择 `A07` 也可能报告。
- `C01`、`C02`：持线程锁时可能挂起，或恢复后使用先前借用的线程局部对象。缩短持锁范围，或核对能否按值保存所需信息。
- `C03`、`C04`：独立任务借用了可能失效的数据，或同一延迟任务被再次消费。复制视图不保活；单独 `std::move` 不执行任务。

版本不匹配时恢复可信工具、清单和头，不用替代路径绕过。缺编译命令时用实际编译选项重新生成数据库；确认命令中只有一个与目标 `file` 对应的输入。查找不到声明时核对实际头路径和定义是否可见。当前只分析直接可解析的调用和有限局部数据流，补查已确认的本地双引号头（最多 64 个），不还原所有配置下的条件编译，也不保证复杂别名或跨函数保活。零诊断不等于没有风险。

## 复核执行栈风险

挂起效果与执行栈归属是两件事。使用支持 `S01` / `S03` 的可信 toolkit 后，可在前面的检查命令中显式加 `--check S01 --check S03`。普通同步 helper 只要从已识别的协程入口或 `bbt_co_async` 经直接调用可达，仍标为 `coroutine_reachable`。开启新栈的提交边不传播当前栈；`bbtco` 和受支持的注册或创建调用中，能直接识别的回调作为新入口。求值实参和初始化捕获仍在调用方执行。未解析的间接调用、普通回调或未标注函数不据此判为原生线程执行；无正向证据时显示 `unknown_domain`，可确定的原生 `main` 函数体显示 `non_coroutine`。

S01 的类型布局缺口独立列为 `S07/STACK_LAYOUT_UNKNOWN`，不计入挂起效果 `A07`。源码线索、Debug/Release 编译帧和[严格入口栈预算](stack-budget.md)回答不同问题；家族阈值与构建帧普查见 pub `tools/stack-usage/README.md`。固定版尚未提供栈规则时，独立指定含该能力的可信 toolkit，不把暂未合入的检出写入 submodule 指针。

维护插件时，按[隔离测试说明](../../scripts/checks/tests/README.md)复验。
