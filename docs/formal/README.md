# 轻量形式化模型检测（TLA+ 试点）

本目录保存 `bbtools-coroutine` 的轻量有界 TLA+ 状态机试点规格，用于设计期或大重构前探索并发交错反例，**不接入默认 CI**。

## 文件

- [`CoWaiterArbitration.tla`](CoWaiterArbitration.tla)：基于 [`bbt/coroutine/sync/CoWaiter.hpp`](../../bbt/coroutine/sync/CoWaiter.hpp) 与 [`bbt/coroutine/sync/CoWaiter.cc`](../../bbt/coroutine/sync/CoWaiter.cc) 抽象的单等待位仲裁模型（`Notify(payload)` / `Timeout` / `Cancel` / `RequestCancel` / `FinishWait`）。
- [`CoWaiterArbitration.cfg`](CoWaiterArbitration.cfg)：Small Scope 有界配置（2 个通知者、`MaxRounds = 2`）。

## 运行方式

需本地准备 `tla2tools.jar`（Java 11+）：

```bash
java -XX:+UseParallelGC -cp /path/to/tla2tools.jar tlc2.TLC \
  -config docs/formal/CoWaiterArbitration.cfg docs/formal/CoWaiterArbitration.tla
```

## 已知边界与状态

- **验证状态**：本机无 `tlc` / `tla2tools.jar`，**尚未执行 TLC 模型检测**；本目录当前仅完成规格起草与静态对照。
- **未建模交错（Small Scope 简化）**：真实实现 [`bbt/coroutine/detail/CoPollEvent.cc`](../../bbt/coroutine/detail/CoPollEvent.cc) 支持在登记完成前锁存提前通知（`INITED/ARMING/ARMED -> PENDING`）；本试点仅建模 `RegisterWait` 之后的 `NotifyWin`，不覆盖提前通知锁存路径。
- **模型漂移风险**：`.tla` 模型与 C++ 运行时源码是分离的；模型通过（即便后续实跑 TLC）不代表当前 C++ 实现没有竞态，也不代表超出 `MaxRounds` / `Notifiers` 边界的交互安全。
- **规则盲区**：TLC 仅守卫显式写出的不变量（`TypeOK`、`NoPayloadOnNonCustomWinner`、`WinnerMatchesPhase`、`SlotReleasedWhenIdle`、`OutputMatchesLastWinner`、`CancelledNeverRegistered`）。
