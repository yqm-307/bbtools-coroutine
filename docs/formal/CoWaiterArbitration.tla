------------------------- MODULE CoWaiterArbitration -------------------------
EXTENDS Naturals, FiniteSets

\* 轻量有界状态机试点：建模 bbt/coroutine/sync/CoWaiter.hpp 与 CoWaiter.cc 中的单等待位
\* 仲裁语义（Wait / Register / Notify(payload) / Timeout / Cancel / RequestCancel / FinishWait）。
\* 仅用于 Small Scope 设计期排雷；不与生产 C++ 实现自动同步。

CONSTANTS
    Notifiers,      \* e.g. {"n1", "n2"}
    MaxRounds       \* 有界等待轮次，防止无限状态空间

VARIABLES
    round,              \* 当前等待轮次 (0..MaxRounds)
    phase,              \* "idle" | "prepared" | "registered" | "resolved"
    winner,             \* "none" | "custom" | "timeout" | "cancelled"
    winnerPayload,      \* "none" | Notifiers（仅 custom 首胜时记录）
    lastWinner,         \* 最近一轮结束时的胜方（用于独立核对 outPayload）
    lastWinnerPayload,  \* 最近一轮结束时的胜方载荷
    outPayload,         \* FinishWait 导出给调用方的载荷
    cancelFlag,         \* Waiter::Cancel() 使当前等待轮次后续 Notify 跳过（不唤醒）
    coroCancel          \* 协程级 RequestCancel()（不随 FinishWait 自动清除）

vars == <<round, phase, winner, winnerPayload, lastWinner, lastWinnerPayload, outPayload, cancelFlag, coroCancel>>

TypeOK ==
    /\ round \in 0..MaxRounds
    /\ phase \in {"idle", "prepared", "registered", "resolved"}
    /\ winner \in {"none", "custom", "timeout", "cancelled"}
    /\ winnerPayload \in {"none"} \cup Notifiers
    /\ lastWinner \in {"none", "custom", "timeout", "cancelled"}
    /\ lastWinnerPayload \in {"none"} \cup Notifiers
    /\ outPayload \in {"none"} \cup Notifiers
    /\ cancelFlag \in BOOLEAN
    /\ coroCancel \in BOOLEAN

Init ==
    /\ round = 0
    /\ phase = "idle"
    /\ winner = "none"
    /\ winnerPayload = "none"
    /\ lastWinner = "none"
    /\ lastWinnerPayload = "none"
    /\ outPayload = "none"
    /\ cancelFlag = FALSE
    /\ coroCancel = FALSE

\* 仅未取消协程可进入等待位准备阶段（预取消见 PreCancelledWait）
PrepareWait ==
    /\ phase = "idle"
    /\ round < MaxRounds
    /\ ~coroCancel
    /\ phase' = "prepared"
    /\ winner' = "none"
    /\ winnerPayload' = "none"
    /\ cancelFlag' = FALSE
    /\ UNCHANGED <<round, lastWinner, lastWinnerPayload, outPayload, coroCancel>>

\* 对应 CoWaiter.cc:159 入口检查：预取消直接返回 Cancelled，不占用等待位、不清 coroCancel
PreCancelledWait ==
    /\ phase = "idle"
    /\ round < MaxRounds
    /\ coroCancel
    /\ round' = round + 1
    /\ lastWinner' = "cancelled"
    /\ lastWinnerPayload' = "none"
    /\ outPayload' = "none"
    /\ UNCHANGED <<phase, winner, winnerPayload, cancelFlag, coroCancel>>

\* 建模另一个未取消协程在后续轮次复用空闲 CoWaiter（区别于同一协程跨轮次不清 coroCancel）
SwitchToFreshCoro ==
    /\ phase = "idle"
    /\ round < MaxRounds
    /\ coroCancel
    /\ coroCancel' = FALSE
    /\ UNCHANGED <<round, phase, winner, winnerPayload, lastWinner, lastWinnerPayload, outPayload, cancelFlag>>

\* 对应 Coroutine.cc:661 登记前复查取消：若已取消则直接决议为 cancelled，不进入 registered
RegisterWait ==
    /\ phase = "prepared"
    /\ IF coroCancel
       THEN /\ phase' = "resolved"
            /\ winner' = "cancelled"
            /\ winnerPayload' = "none"
       ELSE /\ phase' = "registered"
            /\ UNCHANGED <<winner, winnerPayload>>
    /\ UNCHANGED <<round, lastWinner, lastWinnerPayload, outPayload, cancelFlag, coroCancel>>

NotifyWin(n) ==
    /\ phase = "registered"
    /\ winner = "none"
    /\ ~cancelFlag
    /\ phase' = "resolved"
    /\ winner' = "custom"
    /\ winnerPayload' = n
    /\ UNCHANGED <<round, lastWinner, lastWinnerPayload, outPayload, cancelFlag, coroCancel>>

\* 败方 Notify 必须不能覆盖 winner 或 winnerPayload
NotifyLose(n) ==
    /\ phase = "resolved"
    /\ n \in Notifiers
    /\ UNCHANGED vars

TimeoutWin ==
    /\ phase = "registered"
    /\ winner = "none"
    /\ phase' = "resolved"
    /\ winner' = "timeout"
    /\ winnerPayload' = "none"
    /\ UNCHANGED <<round, lastWinner, lastWinnerPayload, outPayload, cancelFlag, coroCancel>>

RequestCoroCancel ==
    /\ ~coroCancel
    /\ (round < MaxRounds \/ phase # "idle")
    /\ coroCancel' = TRUE
    /\ IF phase = "registered" /\ winner = "none"
       THEN /\ phase' = "resolved"
            /\ winner' = "cancelled"
            /\ winnerPayload' = "none"
       ELSE /\ UNCHANGED <<phase, winner, winnerPayload>>
    /\ UNCHANGED <<round, lastWinner, lastWinnerPayload, outPayload, cancelFlag>>

\* Waiter::Cancel() 在空闲时已为 COND_FREE（无效果）；仅在有效等待阶段屏蔽后续 Notify
WaiterCancel ==
    /\ phase \in {"prepared", "registered"}
    /\ ~cancelFlag
    /\ cancelFlag' = TRUE
    /\ UNCHANGED <<round, phase, winner, winnerPayload, lastWinner, lastWinnerPayload, outPayload, coroCancel>>

\* 对应 CoWaiter::_FinishWait：释放等待位并仅在 custom 首胜时导出载荷，不清除协程取消标志
FinishWait ==
    /\ phase = "resolved"
    /\ phase' = "idle"
    /\ round' = round + 1
    /\ lastWinner' = winner
    /\ lastWinnerPayload' = winnerPayload
    /\ outPayload' = IF winner = "custom" THEN winnerPayload ELSE "none"
    /\ winner' = "none"
    /\ winnerPayload' = "none"
    /\ cancelFlag' = FALSE
    /\ UNCHANGED coroCancel

\* 仅在有界轮次耗尽且等待位空闲时允许终止自环，保留其余状态的死锁检测能力
Done ==
    /\ round = MaxRounds
    /\ phase = "idle"
    /\ UNCHANGED vars

Next ==
    \/ PrepareWait
    \/ PreCancelledWait
    \/ SwitchToFreshCoro
    \/ RegisterWait
    \/ \E n \in Notifiers : NotifyWin(n)
    \/ \E n \in Notifiers : NotifyLose(n)
    \/ TimeoutWin
    \/ RequestCoroCancel
    \/ WaiterCancel
    \/ FinishWait
    \/ Done

Spec == Init /\ [][Next]_vars

\* ─── 不变量 ───────────────────────────────────────────────────────────────

\* 单轮一旦决议，非 custom 胜方绝不允许携带载荷；custom 胜方必带有效 Notifier 载荷
NoPayloadOnNonCustomWinner ==
    /\ (winner \in {"timeout", "cancelled", "none"}) => (winnerPayload = "none")
    /\ (winner = "custom") => (winnerPayload \in Notifiers)

\* 只有在 resolved 状态才可能存在胜方
WinnerMatchesPhase ==
    (phase \in {"idle", "prepared", "registered"}) => (winner = "none" /\ winnerPayload = "none")

\* 回到 idle 后，未决议状态必须彻底释放等待位（可进入下一轮）
SlotReleasedWhenIdle ==
    (phase = "idle") => (winner = "none" /\ winnerPayload = "none" /\ ~cancelFlag)

\* 输出载荷必须与最近一轮首胜一致；非 custom 结束时必须为空
OutputMatchesLastWinner ==
    /\ (lastWinner = "custom") => (outPayload = lastWinnerPayload /\ outPayload \in Notifiers)
    /\ (lastWinner # "custom") => (outPayload = "none")

\* 已取消的协程绝不应处于已登记等待态
CancelledNeverRegistered ==
    (phase = "registered") => ~coroCancel

=============================================================================
