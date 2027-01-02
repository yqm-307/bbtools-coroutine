------------------------- MODULE CoWaiterArbitration -------------------------
EXTENDS Naturals, FiniteSets

\* 轻量有界状态机试点：建模 bbt/coroutine/sync/CoWaiter.hpp 与 CoWaiter.cc 中的单等待位
\* 仲裁语义（Wait / Register / Notify(payload) / Timeout / Cancel / FinishWait）。
\* 仅用于 Small Scope 设计期排雷；不与生产 C++ 实现自动同步。

CONSTANTS
    Notifiers,      \* e.g. {"n1", "n2"}
    MaxRounds       \* 有界等待轮次，防止无限状态空间

VARIABLES
    round,          \* 当前等待轮次 (0..MaxRounds)
    phase,          \* "idle" | "prepared" | "registered" | "resolved"
    winner,         \* "none" | "custom" | "timeout" | "cancelled"
    winnerPayload,  \* "none" | Notifiers（仅 custom 首胜时记录）
    outPayload,     \* FinishWait 导出给调用方的载荷
    cancelFlag,     \* Waiter::Cancel() 使后续 Notify 跳过（不唤醒）
    coroCancel      \* 协程级 RequestCancel()

vars == <<round, phase, winner, winnerPayload, outPayload, cancelFlag, coroCancel>>

TypeOK ==
    /\ round \in 0..MaxRounds
    /\ phase \in {"idle", "prepared", "registered", "resolved"}
    /\ winner \in {"none", "custom", "timeout", "cancelled"}
    /\ winnerPayload \in {"none"} \cup Notifiers
    /\ outPayload \in {"none"} \cup Notifiers
    /\ cancelFlag \in BOOLEAN
    /\ coroCancel \in BOOLEAN

Init ==
    /\ round = 0
    /\ phase = "idle"
    /\ winner = "none"
    /\ winnerPayload = "none"
    /\ outPayload = "none"
    /\ cancelFlag = FALSE
    /\ coroCancel = FALSE

PrepareWait ==
    /\ phase = "idle"
    /\ round < MaxRounds
    /\ phase' = "prepared"
    /\ winner' = "none"
    /\ winnerPayload' = "none"
    /\ outPayload' = "none"
    /\ cancelFlag' = FALSE
    /\ UNCHANGED <<round, coroCancel>>

RegisterWait ==
    /\ phase = "prepared"
    /\ phase' = "registered"
    /\ UNCHANGED <<round, winner, winnerPayload, outPayload, cancelFlag, coroCancel>>

NotifyWin(n) ==
    /\ phase = "registered"
    /\ winner = "none"
    /\ ~cancelFlag
    /\ phase' = "resolved"
    /\ winner' = "custom"
    /\ winnerPayload' = n
    /\ UNCHANGED <<round, outPayload, cancelFlag, coroCancel>>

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
    /\ UNCHANGED <<round, outPayload, cancelFlag, coroCancel>>

RequestCoroCancel ==
    /\ ~coroCancel
    /\ coroCancel' = TRUE
    /\ IF phase = "registered" /\ winner = "none"
       THEN /\ phase' = "resolved"
            /\ winner' = "cancelled"
            /\ winnerPayload' = "none"
       ELSE /\ UNCHANGED <<phase, winner, winnerPayload>>
    /\ UNCHANGED <<round, outPayload, cancelFlag>>

\* Waiter::Cancel() 只屏蔽后续 Notify，不直接唤醒等待者
WaiterCancel ==
    /\ ~cancelFlag
    /\ cancelFlag' = TRUE
    /\ UNCHANGED <<round, phase, winner, winnerPayload, outPayload, coroCancel>>

FinishWait ==
    /\ phase = "resolved"
    /\ phase' = "idle"
    /\ round' = round + 1
    /\ outPayload' = IF winner = "custom" THEN winnerPayload ELSE "none"
    /\ winner' = "none"
    /\ winnerPayload' = "none"
    /\ cancelFlag' = FALSE
    /\ coroCancel' = FALSE

Next ==
    \/ PrepareWait
    \/ RegisterWait
    \/ \E n \in Notifiers : NotifyWin(n)
    \/ \E n \in Notifiers : NotifyLose(n)
    \/ TimeoutWin
    \/ RequestCoroCancel
    \/ WaiterCancel
    \/ FinishWait

Spec == Init /\ [][Next]_vars

\* ─── 不变量 ───────────────────────────────────────────────────────────────

\* 单轮一旦决议，非 custom 胜方绝不允许携带载荷
NoPayloadOnNonCustomWinner ==
    (winner \in {"timeout", "cancelled", "none"}) => (winnerPayload = "none")

\* 只有在 resolved 状态才可能存在胜方
WinnerMatchesPhase ==
    (phase \in {"idle", "prepared", "registered"}) => (winner = "none" /\ winnerPayload = "none")

\* 回到 idle 后，未决议状态必须彻底释放等待位（可进入下一轮）
SlotReleasedWhenIdle ==
    (phase = "idle") => (winner = "none" /\ winnerPayload = "none" /\ ~cancelFlag)

=============================================================================
