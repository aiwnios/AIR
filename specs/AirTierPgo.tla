----------------------------- MODULE AirTierPgo -----------------------------
(*
 * Formal TLA+ specification of AIR's 3-tier JIT state machine
 * (vendor/air/src/tier.c) and thread-safe PGO profile container
 * (vendor/air/src/pgo.c).
 *
 * Models:
 *   1. Wait-free CAS promotion: T0 -> COMPILING_T1 -> T1 -> COMPILING_T2 -> T2
 *      including concurrent callers entering T0/T1 before target swap, OOM
 *      allocation failures falling back safely, and deferred pgo_counters
 *      lifetime until air_tier_entry_free() after caller quiescence.
 *   2. Concurrent AirPgoProfile mutations (add_ex / load / merge_save) under
 *      pgoLock and g_pgo_save_lock.
 *)
EXTENDS Integers, FiniteSets

CONSTANTS
    Threads,      \* e.g. {1, 2, 3}
    MaxProfOps    \* e.g. 2

VARIABLES
    \* --- Tier JIT entry state (AirTierEntry) ---
    tierState,        \* "T0", "COMPILING_T1", "T1", "COMPILING_T2", "T2", "FREED"
    activeTier,       \* 0, 1, 2
    targetTier,       \* 0, 1, 2 (which buffer te->target points to)
    hasCode,          \* [0..2 -> BOOLEAN]
    snapshotAlive,    \* BOOLEAN (te->f cloned IR)
    pgoCountersState, \* "NONE", "LIVE", "FREED"
    teardownStarted,  \* BOOLEAN
    \* --- Per-thread JIT caller/promoter state ---
    pc,               \* [Threads -> string]
    inTierBody,       \* [Threads -> {-1, 0, 1, 2}] (-1 = outside JIT body)
    t1Promoters,      \* count of threads that won T0->T1 CAS
    t2Promoters,      \* count of threads that won T1->T2 CAS
    \* --- AirPgoProfile state ---
    pgoLock,          \* "NONE" \cup Threads
    saveLock,         \* "NONE" \cup Threads
    profEntries,      \* 0..MaxProfOps
    profOpsDone       \* 0..MaxProfOps

vars == <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
          pgoCountersState, teardownStarted, pc, inTierBody,
          t1Promoters, t2Promoters, pgoLock, saveLock, profEntries, profOpsDone>>

Init ==
    /\ tierState = "T0"
    /\ activeTier = 0
    /\ targetTier = 0
    /\ hasCode = [i \in 0..2 |-> (i = 0)]
    /\ snapshotAlive = TRUE
    /\ pgoCountersState = "NONE"
    /\ teardownStarted = FALSE
    /\ pc = [t \in Threads |-> "IDLE"]
    /\ inTierBody = [t \in Threads |-> -1]
    /\ t1Promoters = 0
    /\ t2Promoters = 0
    /\ pgoLock = 0
    /\ saveLock = 0
    /\ profEntries = 0
    /\ profOpsDone = 0

(* ---- Concurrent JIT callers entering entry stub & reading te->target ---- *)

EnterStub(t) ==
    /\ ~teardownStarted
    /\ tierState /= "FREED"
    /\ pc[t] = "IDLE"
    /\ inTierBody[t] = -1
    /\ LET tgt == targetTier
       IN /\ inTierBody' = [inTierBody EXCEPT ![t] = tgt]
          /\ pc' = [pc EXCEPT ![t] = IF tgt = 0 THEN "EXEC_T0"
                                      ELSE IF tgt = 1 THEN "EXEC_T1"
                                      ELSE "EXEC_T2"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, t1Promoters, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

ExitBody(t) ==
    /\ pc[t] \in {"EXEC_T0", "EXEC_T1", "EXEC_T2"}
    /\ inTierBody' = [inTierBody EXCEPT ![t] = -1]
    /\ pc' = [pc EXCEPT ![t] = "IDLE"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, t1Promoters, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

(* ---- T0 -> T1 Promotion (countdown hit or air_tier_promote(te, 1)) ---- *)

TryStartPromoteT1(t) ==
    /\ ~teardownStarted
    /\ pc[t] = "EXEC_T0"
    /\ tierState = "T0"
    /\ tierState' = "COMPILING_T1"
    /\ t1Promoters' = t1Promoters + 1
    /\ pc' = [pc EXCEPT ![t] = "BUILD_T1"]
    /\ UNCHANGED <<activeTier, targetTier, hasCode, snapshotAlive, pgoCountersState,
                   teardownStarted, inTierBody, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

FinishPromoteT1Ok(t) ==
    /\ pc[t] = "BUILD_T1"
    /\ snapshotAlive
    /\ hasCode' = [hasCode EXCEPT ![1] = TRUE]
    /\ pgoCountersState' = "LIVE"
    /\ activeTier' = 1
    /\ targetTier' = 1
    /\ tierState' = "T1"
    /\ inTierBody' = [inTierBody EXCEPT ![t] = 1]
    /\ pc' = [pc EXCEPT ![t] = "EXEC_T1"]
    /\ UNCHANGED <<snapshotAlive, teardownStarted, t1Promoters, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

FinishPromoteT1Fail(t) ==
    /\ pc[t] = "BUILD_T1"
    /\ snapshotAlive
    \* tier_promote_t1 OOM fallback: release snapshot and fall back to T0 cleanly.
    /\ snapshotAlive' = FALSE
    /\ tierState' = "T2"
    /\ targetTier' = 0
    /\ inTierBody' = [inTierBody EXCEPT ![t] = 0]
    /\ pc' = [pc EXCEPT ![t] = "EXEC_T0"]
    /\ UNCHANGED <<activeTier, hasCode, pgoCountersState, teardownStarted,
                   t1Promoters, t2Promoters, pgoLock, saveLock, profEntries, profOpsDone>>

(* ---- T1 -> T2 Promotion (countdown hit or air_tier_promote(te, 2)) ---- *)

TryStartPromoteT2(t) ==
    /\ ~teardownStarted
    /\ pc[t] = "EXEC_T1"
    /\ tierState = "T1"
    /\ tierState' = "COMPILING_T2"
    /\ t2Promoters' = t2Promoters + 1
    /\ pc' = [pc EXCEPT ![t] = "BUILD_T2"]
    /\ UNCHANGED <<activeTier, targetTier, hasCode, snapshotAlive, pgoCountersState,
                   teardownStarted, inTierBody, t1Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

FinishPromoteT2Ok(t) ==
    /\ pc[t] = "BUILD_T2"
    /\ snapshotAlive
    \* Reads te->pgo_counters (still LIVE), releases te->f snapshot, keeps
    \* te->pgo_counters LIVE so concurrent in-flight EXEC_T1 threads never UAF!
    /\ pgoCountersState = "LIVE"
    /\ hasCode' = [hasCode EXCEPT ![2] = TRUE]
    /\ snapshotAlive' = FALSE
    /\ activeTier' = 2
    /\ targetTier' = 2
    /\ tierState' = "T2"
    /\ inTierBody' = [inTierBody EXCEPT ![t] = 2]
    /\ pc' = [pc EXCEPT ![t] = "EXEC_T2"]
    /\ UNCHANGED <<pgoCountersState, teardownStarted, t1Promoters, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

FinishPromoteT2Fail(t) ==
    /\ pc[t] = "BUILD_T2"
    /\ snapshotAlive
    /\ snapshotAlive' = FALSE
    /\ tierState' = "T2"
    /\ targetTier' = IF hasCode[1] THEN 1 ELSE 0
    /\ inTierBody' = [inTierBody EXCEPT ![t] = IF hasCode[1] THEN 1 ELSE 0]
    /\ pc' = [pc EXCEPT ![t] = IF hasCode[1] THEN "EXEC_T1" ELSE "EXEC_T0"]
    /\ UNCHANGED <<activeTier, hasCode, pgoCountersState, teardownStarted,
                   t1Promoters, t2Promoters, pgoLock, saveLock, profEntries, profOpsDone>>

(* ---- air_tier_entry_free() after callers quiesce ---- *)

QuiesceAndFree ==
    /\ ~teardownStarted
    /\ tierState = "T2"
    /\ \A t \in Threads : pc[t] = "IDLE" /\ inTierBody[t] = -1
    /\ teardownStarted' = TRUE
    /\ tierState' = "FREED"
    /\ snapshotAlive' = FALSE
    /\ hasCode' = [i \in 0..2 |-> FALSE]
    /\ pgoCountersState' = IF pgoCountersState = "LIVE" THEN "FREED" ELSE pgoCountersState
    /\ UNCHANGED <<activeTier, targetTier, pc, inTierBody, t1Promoters, t2Promoters,
                   pgoLock, saveLock, profEntries, profOpsDone>>

(* ---- Concurrent AirPgoProfile operations (add_ex / load / merge_save) ---- *)

PgoAddAcquire(t) ==
    /\ profOpsDone < MaxProfOps
    /\ pc[t] = "IDLE"
    /\ pgoLock = 0
    /\ pgoLock' = t
    /\ pc' = [pc EXCEPT ![t] = "PGO_ADD"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, saveLock, profEntries, profOpsDone>>

PgoAddFinish(t) ==
    /\ pc[t] = "PGO_ADD"
    /\ pgoLock = t
    /\ profEntries' = IF profEntries < MaxProfOps THEN profEntries + 1 ELSE profEntries
    /\ profOpsDone' = profOpsDone + 1
    /\ pgoLock' = 0
    /\ pc' = [pc EXCEPT ![t] = "IDLE"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, saveLock>>

PgoMergeSaveAcquireSave(t) ==
    /\ profOpsDone < MaxProfOps
    /\ pc[t] = "IDLE"
    /\ saveLock = 0
    /\ saveLock' = t
    /\ pc' = [pc EXCEPT ![t] = "PGO_SAVE_LOCK_PROF"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, pgoLock, profEntries, profOpsDone>>

PgoMergeSaveCopy(t) ==
    /\ pc[t] = "PGO_SAVE_LOCK_PROF"
    /\ saveLock = t
    /\ pgoLock = 0
    /\ pgoLock' = t
    /\ pc' = [pc EXCEPT ![t] = "PGO_SAVE_UNLOCK_PROF"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, saveLock, profEntries, profOpsDone>>

PgoMergeSaveFinish(t) ==
    /\ pc[t] = "PGO_SAVE_UNLOCK_PROF"
    /\ saveLock = t
    /\ pgoLock = t
    /\ pgoLock' = 0
    /\ saveLock' = 0
    /\ profOpsDone' = profOpsDone + 1
    /\ pc' = [pc EXCEPT ![t] = "IDLE"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, profEntries>>

PgoLoadAcquire(t) ==
    /\ profOpsDone < MaxProfOps
    /\ pc[t] = "IDLE"
    /\ pgoLock = 0
    /\ pgoLock' = t
    /\ pc' = [pc EXCEPT ![t] = "PGO_LOAD"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, saveLock, profEntries, profOpsDone>>

PgoLoadFinish(t) ==
    /\ pc[t] = "PGO_LOAD"
    /\ pgoLock = t
    /\ pgoLock' = 0
    /\ profOpsDone' = profOpsDone + 1
    /\ pc' = [pc EXCEPT ![t] = "IDLE"]
    /\ UNCHANGED <<tierState, activeTier, targetTier, hasCode, snapshotAlive,
                   pgoCountersState, teardownStarted, inTierBody, t1Promoters,
                   t2Promoters, saveLock, profEntries>>

Done ==
    /\ tierState = "FREED"
    /\ profOpsDone >= MaxProfOps
    /\ \A t \in Threads : pc[t] = "IDLE"
    /\ UNCHANGED vars

Next ==
    \/ \E t \in Threads :
         \/ EnterStub(t)
         \/ ExitBody(t)
         \/ TryStartPromoteT1(t)
         \/ FinishPromoteT1Ok(t)
         \/ FinishPromoteT1Fail(t)
         \/ TryStartPromoteT2(t)
         \/ FinishPromoteT2Ok(t)
         \/ FinishPromoteT2Fail(t)
         \/ PgoAddAcquire(t)
         \/ PgoAddFinish(t)
         \/ PgoMergeSaveAcquireSave(t)
         \/ PgoMergeSaveCopy(t)
         \/ PgoMergeSaveFinish(t)
         \/ PgoLoadAcquire(t)
         \/ PgoLoadFinish(t)
    \/ QuiesceAndFree
    \/ Done

Spec == Init /\ [][Next]_vars

(* ---- Safety Invariants ---- *)

TypeOK ==
    /\ tierState \in {"T0", "COMPILING_T1", "T1", "COMPILING_T2", "T2", "FREED"}
    /\ activeTier \in {0, 1, 2}
    /\ targetTier \in {0, 1, 2}
    /\ snapshotAlive \in BOOLEAN
    /\ pgoCountersState \in {"NONE", "LIVE", "FREED"}
    /\ teardownStarted \in BOOLEAN
    /\ t1Promoters \in 0..1
    /\ t2Promoters \in 0..1

Inv_SingleCompilerPerTier ==
    /\ t1Promoters <= 1
    /\ t2Promoters <= 1
    /\ Cardinality({t \in Threads : pc[t] = "BUILD_T1"}) <= 1
    /\ Cardinality({t \in Threads : pc[t] = "BUILD_T2"}) <= 1

Inv_TargetAlwaysValid ==
    (tierState /= "FREED") => hasCode[targetTier]

Inv_NoBodyExecutionAfterFree ==
    (tierState = "FREED") => \A t \in Threads : inTierBody[t] = -1

Inv_NoCounterUAF ==
    (\E t \in Threads : inTierBody[t] = 1) => (pgoCountersState = "LIVE")

Inv_NoSnapshotUAF ==
    (\E t \in Threads : pc[t] \in {"BUILD_T1", "BUILD_T2"}) => snapshotAlive

Inv_NoDeadlockLockOrder ==
    \* Strict lock hierarchy: saveLock -> pgoLock (never acquire saveLock under pgoLock),
    \* and neither lock is ever leaked once a thread returns to IDLE.
    /\ \A t \in Threads : (pgoLock = t) => pc[t] \in {"PGO_ADD", "PGO_LOAD", "PGO_SAVE_UNLOCK_PROF"}
    /\ \A t \in Threads : (saveLock = t) => pc[t] \in {"PGO_SAVE_LOCK_PROF", "PGO_SAVE_UNLOCK_PROF"}

=============================================================================
