# 协程检查插件测试

契约与接入见[协程检查指南](../../../docs/guides/safety-check.md)。由可信安装的 `bbt-check` 驱动，仅检查源码语法，不链接或执行样本（尤其不要执行 B01 样本）。不注册到 CTest，不依赖私有缓存。

从协程仓根目录执行，需 Python 3.11+、PATH 中的 `clangd` 和 `c++`、与本仓 `bbt/` 配套的 `scripts/checks/plugin.json` 及其插件代码：

```sh
BBT_CHECK=/absolute/trusted/install/bbt_check.py \
  python3 -B -m unittest discover -s scripts/checks/tests -v
```

测试逐组复制本仓真实 `bbt/` 和对应夹具到临时目录，生成绝对路径、`-I` 指向扫描根的 C++17 CDB，并显式选择 `.cc`；可信清单留在扫描树以外。插件/CLI 未就绪会在 `setUpClass` 明确报错，不记作通过。单个 CLI 子进程有硬超时。不依赖引擎实现模块，不要求安装额外 Python 包。

| 样本 | 能区分的错误 |
| --- | --- |
| `mixed` | 同一 TU 同时命中 B01 旧引用再用和 A02 漏 await；单跑并集合跑按完整诊断（含 evidence/指纹）对账；合跑只请求一次主 AST。分别只修一处，另一处原样保留；同一定位和指纹有双语诊断及修法。 |
| `chain` | 从头文件契约跨两个 TU 穿过漏标中间层与有出口的递归环；最短可核查路径应包含跨 TU 调用点和源声明。同步环、入口 lambda 和提交者无冗余诊断；补齐两侧声明、定义和调用后净结果。 |
| `markers` | 同名重载不得共享契约；注释和未激活分支不是标记，真实简单包装有效，外层标记不罩住内层调用。A04 必须给出显式声明和定义的两处位置；A03/A06 单独选择时有告警仍 exit 0。 |
| `boundaries` | 同步虚接口重写与 async 虚接口调用分别定位；普通 lambda 不享受入口豁免；受管入口的初始化捕获、绑定实参仍在当前上下文求值；仅绑定不传播；`bbtco_sleep` 必须关联真实框架契约头。 |
| `unknown` | 已标记的未知指针调用只能记 A07 缺口，不给 A03/A06 同步结论；exit 2 保留同 TU 的 A02。另去掉一份所选 TU 的 CDB 项，核对仍解析的 TU 的发现。 |
| `mixed` 的失败变体 | 显式请求缺失插件或只对临时副本中清单钉住的真实头做字节漂移，均 exit 2，报告指向失败输入，保留 B01，不默默降为普通扫描。 |

`// site:…` 绑定一基行号；不硬编码列（通用 JSON 未承诺列）、插件内部 facts 键或本地绝对路径。诊断集合按规则、文件、行和等级精确对账；证据须包含真实源位置，不接受只有被调名的描述。没有断言反映运行时行为、完整 GCC/Clang 分发兼容性，或引擎独有的加载失败矩阵。

## 测试自验（无插件可运行）

```sh
python3 -B -m unittest discover -s scripts/checks/tests -v -k OracleSelfTest
```

自验核对真实头复制和 CDB，主动喂入缺失、移位、重复、空证据的报告片段以验证断言会拒绝它们；未知项要求 `code=A07` 或 `id=A07` 且位置准确。报告片段只测试 oracle，不会代替真实 CLI 或标作验收通过。

## P6 §8.4 协程安全专项（C01–C04）

从仓根顺序运行，沿用上述真实头、CDB 与可信 CLI；不链接、不运行 C++ 样本：

```sh
BBT_CHECK=/absolute/trusted/install/bbt_check.py \
  python3 -B -m unittest discover -s scripts/checks/tests -p test_safety.py -v
```

插件未就绪时可用同一命令去掉 `BBT_CHECK`、加 `-k SafetyFixtureSyntax`，只验证真实头下的 `-fsyntax-only` 与定位标记；这不替代 CLI 验收。C01–C04 合选与逐项单选均须 exit 0、无解析缺口，按 ID / 文件 / 行 / `warning` 精确对账，且单选诊断（含证据、指纹）须等于合选的对应子集。正反例在同一 TU，未列入期望的任何发现均为失败。

| 规则 | 应报与对照 |
| --- | --- |
| C01 `native-lock-across-suspend` | 在真实 sleep、yield 和漏 await 的已标注直调处报，关联持锁声明；同名同步重载、显式解锁、离开作用域、`defer_lock` 和真实协程锁均不报。 |
| C02 `tls-borrow-across-suspend` | 在实际使用旧 TLS 地址或引用处报，关联借用与挂起（含漏 await）；挂起前使用、恢复后重新获取地址、复制整数值均不报。 |
| C03 `detached-borrow` | 在 `bbtco` / `bbtco_ref` / fire 提交处报，关联实际引用捕获、局部字符串视图、直接 `std::ref` 和单局部 bind/fire 的 `std::cref`；无实际捕获、按值持有、当前协程 `.Run()` 均不报。 |
| C04 `operation-reuse` | 在 fire→`.Run()` 或 `.Run()`→fire 的第二次消费处报，关联操作声明与首次消费；孤立 `std::move`、赋入新操作和重复顺序调用均不报。 |

范围仅限直接挂起事实和局部操作流；不验运行时迁移/寿命、复杂别名/保活、跨 TU 传播或未知间接调用。声明传播与标记配对仍由原 A 组测试验证。
