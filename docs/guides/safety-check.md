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

**仓内检查**可直接使用 `bbtools-pub` 固定的 `bbt-agent-toolkit`。插件和 `bbt/` 头必须来自同一协程库修订；v2.0 插件默认从扫描根校验 `bbt/coroutine/` 下的 13 个契约头。

**外部消费方**如需 `--header-root PACKAGE=DIR` 或 `--dep-root DIR`，须使用支持这些参数的可信 toolkit（例如 `44dda6f`）。若固定版本不支持，可从匹配的可信检出单独归档 `tools/lint`，无需更改本仓的子模块固定版本。

依赖位于 `third-party/` 或独立安装目录时，传 `--header-root bbtco=<coroutine-dir>`：`<coroutine-dir>` 是直接包含匹配版本 `bbt/` 的、已存在且不经过符号链接的规范绝对目录。校验失败不会回退到扫描根。不要用符号链接或按扫描代码重算摘要来规避校验。

## 检查一个目标

以本库示例为例，在协程仓根运行（CMake 的 Boost 1.90 `context` 查找方式见[调用手册](api-reference.md)）。

```sh
cmake -S . -B build-safety -G Ninja -DNEED_EXAMPLE=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 -IB "$BBT_CHECK" --root "$PWD" --cdb "$PWD/build-safety/compile_commands.json" \
  --tu examples/async/main.cc --plugin "$BBTCO_PLUGIN" --lang zh
```

不指定 `--check` 时运行通用和协程规则；要缩小范围，可传 `--check A02 --check B01`，分别检查挂起调用漏标和容器旧借用。多个编译单元重复传 `--tu`，路径相对扫描根。默认显示文本诊断，`--format json` 可读结构化证据。

在外部消费方，使用支持相应参数的工具，从项目根选择自己的编译单元，另行指定依赖的契约头根：

```sh
python3 -IB "$BBT_CHECK" --root "$PWD" --cdb "$PWD/build/compile_commands.json" \
  --tu src/main.cc --plugin "$BBTCO_PLUGIN" --header-root "bbtco=$BBT_COROUTINE_DIR"
```

`--header-root` 不改变扫描根、待查文件或包含路径；编译数据库必须已经指向同一份头。头文件摘要匹配也不代表调用或注解一定来自该头，插件还会核对实际解析来源。

如需检查项目外的其他依赖声明，再用 `--dep-root DIR` 指定依赖头目录，可重复传入。插件只使用 clangd 确认实际包含的头；该选项不改变编译器的包含路径。

| 退出码 | 含义 |
|---|---|
| `0` | 所选检查完成；可有警告 |
| `1` | 覆盖完整，但有契约错误 |
| `2` | 检查不完整，例如插件或编译命令缺失；优先于 `1`，已有发现仍会显示 |

严格模式是默认行为。逐步接入时可加 `--advisory`，把契约错误降为警告，不放过缺失输入或覆盖缺口。不用命中数代替退出码。

## 让构建目标按检查结果放行

在本仓可用 `-DBBT_COROUTINE_ENABLE_SAFETY_CHECK=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DNEED_EXAMPLE=ON`，同时传入 `-DBBT_CHECK="$BBT_CHECK" -DBBTCO_PLUGIN="$BBTCO_PLUGIN"`。用 Ninja 或 Makefiles 配置后，构建 `coroutine_safety_check` 即可运行选定示例的严格检查；这些示例目标也依赖此检查。本地开关默认关闭；普通 CI 的 `build-test` 对非 `docs-only` 变更启用严格检查并运行插件测试，任一失败都会使该 job 失败。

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

执行域与是否挂起是两回事。`CoOnly` 要求受管协程，`NativeOnly` 要求原生宿主；`bbt_co_async` 隐含 `CoOnly`，但不挂起的函数也可以有域前提。域标注只声明前提，不切换当前执行域。

| 规则 | 检查什么 |
|---|---|
| `D01` | 调用链跨入错误的执行域，或同时要求互斥的执行域。 |
| `D02` | 声明与定义的显式域标注不一致，或公开声明未写明定义推导出的域前提。仅 `bbt_co_async` 的声明不一致归 `A04`。 |
| `D03` | 通过基类转换、虚接口或成员例外放宽 `CoRuntimeOnly` 类型的执行域。 |
| `D04` | 不限域的接口、字段或静态存储暴露纯协程类型；包装成智能指针也不解除约束。 |
| `D05` | 通过任务捕获或参数把纯协程能力传过执行域边界；任务体在协程中运行，不保证闭包也在那里释放。跨域传普通数据，在任务体内取得所需对象。 |
| `D06` | 无法验证执行域，例如目标被类型擦除、间接调用无法解析、宏或基类来源不可信。这是退出码 `2` 的覆盖缺口，不是同步或不限域的证据；同一处间接调用已报 `A07` 时不再重复报 `D06`。 |

`D01`–`D05` 是严格模式下的契约错误。

版本不匹配时恢复可信工具、清单和头，不用替代路径绕过。缺编译命令时用实际编译选项重新生成数据库；确认命令中只有一个与目标 `file` 对应的输入。查找不到声明时核对实际头路径和定义是否可见。当前只分析直接可解析的调用和有限局部数据流，补查已确认包含的声明头（最多 64 个，指定 `--dep-root` 时为 256 个），不还原所有配置下的条件编译，也不保证复杂别名或跨函数保活。零诊断不等于没有风险。

维护插件时，按[隔离测试说明](../../scripts/checks/tests/README.md)复验。普通 CI 使用已固定的 toolkit，并且仅以 `BBT_CHECK_IN_REPO_ONLY=1` 跳过两个需要 `--header-root` 的外部消费方用例；使用支持外部消费方参数的工具完整复验时不设置此变量。

## 普通 C++ 编译能保证什么

普通编译只在类型信息可见时提供有限防线：受约束的提交模板在类型擦除前拒绝可识别的纯协程可调用对象及其包装；`bbt_co_bind` 还检查实参和结果类型，受限操作不能交给 `bbt_co_fire`。域标注在 Clang 下是供工具读取的属性，在其他编译器下为空；`CoRuntimeOnly` 不会给构造或析构自动加检查，既有动态入口检查仍有效。

编译器不会据此检查任意调用链、lambda 的捕获字段、用户类型的字段或已擦除的目标，也不会证明对象在哪个域释放。编译通过不能替代严格检查；严格检查本身也只覆盖实际扫描到的编译配置和可验证的调用路径。执行域与所有权规则见[运行时契约](../architecture/core-runtime-contract.md#121-上下文真源与-coruntimeonly)。

## 复核执行栈风险

挂起效果与执行栈归属是两件事。使用支持 `S01` / `S03` 的可信 toolkit 后，可在前面的检查命令中显式加 `--check S01 --check S03`。普通同步 helper 只要从已识别的协程入口或 `bbt_co_async` 经直接调用可达，仍标为 `coroutine_reachable`。开启新栈的提交边不传播当前栈；`bbtco` 和受支持的注册或创建调用中，能直接识别的回调作为新入口。求值实参和初始化捕获仍在调用方执行。未解析的间接调用、普通回调或未标注函数不据此判为原生线程执行；无正向证据时显示 `unknown_domain`，可确定的原生 `main` 函数体显示 `non_coroutine`。

S01 的类型布局缺口独立列为 `S07/STACK_LAYOUT_UNKNOWN`，既不是挂起效果缺口 `A07`，也不是执行域缺口 `D06`。源码线索、Debug/Release 编译帧和[严格入口栈预算](stack-budget.md)回答不同问题；家族阈值与构建帧普查见 pub `tools/stack-usage/README.md`。固定版尚未提供栈规则时，独立指定含该能力的可信 toolkit，不把暂未合入的检出写入 submodule 指针。
