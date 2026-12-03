---------------------------- MODULE KvInterleave ----------------------------
EXTENDS Naturals, Sequences, FiniteSets

(***************************************************************************
 Proposed recovery policy, not a description of llama.cpp-omni today.

 An immutable event ID names an accepted input or a speculative output.
 ledger is the canonical ordered transcript; kv is a rebuildable projection.
 An interrupt removes only unacknowledged output events from ledger. Inputs
 are retained even when they arrived after a removed output. Admission of KV
 jobs closes, revision changes, old jobs retire, and Replay rebuilds the KV.

 Replay is ONE ABSTRACT ACTION. A real backend must fence old writers and
 recompute causal descendants of removed context, including retained inputs.
 Selecting surviving tensor rows is not an implementation of Replay.

 MaxEvents and MaxInterrupts bound the TEST SCENARIO, not identifier wraparound
 in the production protocol. Closing/Closed are explicit scenario termination.
 No action is disabled by an arbitrary maximum revision.
***************************************************************************)

CONSTANTS MaxEvents, MaxInterrupts, KvCapacity

ASSUME /\ MaxEvents \in Nat \ {0}
       /\ MaxInterrupts \in Nat
       /\ KvCapacity \in Nat
       /\ KvCapacity >= 3

Events == 1..MaxEvents
SystemPrefix == 0             \* Reserved content identity, distinct from all events
MaxRevision == MaxEvents + MaxInterrupts

SeqSet(s) == {s[i] : i \in 1..Len(s)}

RECURSIVE Keep(_, _)
Keep(s, keepSet) ==
    IF s = <<>> THEN <<>>
    ELSE IF Head(s) \in keepSet
         THEN <<Head(s)>> \o Keep(Tail(s), keepSet)
         ELSE Keep(Tail(s), keepSet)

VARIABLES
    scenario,            \* Open | Closing | Closed
    recovery,            \* Ready | Recovering
    nextEvent,
    eventKind,           \* Events -> Unused | Input | Output
    ledger,              \* Ordered canonical transcript, including pending work
    acceptedInputs,      \* Independent history: never erased by rollback/prune
    acknowledgedOutputs, \* Abstract contiguous playout acknowledgements
    cancelledOutputs,
    applied,             \* Events already processed, including evicted history
    forgotten,           \* Explicit event IDs evicted from physical KV only
    kv,                  \* Content, not just a scalar length
    revision,
    interruptCount,
    job,                 \* One KV writer; old revision may remain in flight
    lastCompletion       \* History witness for stale-commit checks

vars == <<scenario, recovery, nextEvent, eventKind, ledger, acceptedInputs,
          acknowledgedOutputs, cancelledOutputs, applied, forgotten, kv,
          revision, interruptCount, job, lastCompletion>>

InputEvents == {e \in Events : eventKind[e] = "Input"}
OutputEvents == {e \in Events : eventKind[e] = "Output"}
IssuedEvents == 1..(nextEvent - 1)
Pending == Keep(ledger, SeqSet(ledger) \ applied)
UnacknowledgedOutputs == OutputEvents \ (acknowledgedOutputs \cup cancelledOutputs)
RetainedApplied == Keep(ledger, applied \ forgotten)
ExpectedKv == <<SystemPrefix>> \o RetainedApplied

Init ==
    /\ scenario = "Open"
    /\ recovery = "Ready"
    /\ nextEvent = 1
    /\ eventKind = [e \in Events |-> "Unused"]
    /\ ledger = <<>>
    /\ acceptedInputs = <<>>
    /\ acknowledgedOutputs = {}
    /\ cancelledOutputs = {}
    /\ applied = {}
    /\ forgotten = {}
    /\ kv = <<SystemPrefix>>
    /\ revision = 0
    /\ interruptCount = 0
    /\ job = [active |-> FALSE, event |-> 0, revision |-> 0]
    /\ lastCompletion = [outcome |-> "None", jobRevision |-> 0,
                          observedRevision |-> 0, observedRecovery |-> "Ready"]

AcceptInput ==
    /\ scenario = "Open"
    /\ nextEvent <= MaxEvents
    /\ eventKind' = [eventKind EXCEPT ![nextEvent] = "Input"]
    /\ ledger' = Append(ledger, nextEvent)
    /\ acceptedInputs' = Append(acceptedInputs, nextEvent)
    /\ nextEvent' = nextEvent + 1
    /\ UNCHANGED <<scenario, recovery, acknowledgedOutputs, cancelledOutputs,
                   applied, forgotten, kv, revision, interruptCount, job,
                   lastCompletion>>

(***************************************************************************
 A symbolic speculative output event stands for a chunk proposed by the LLM.
 Token contents and numerical inference are outside this protocol model.
***************************************************************************)
ProposeOutput ==
    /\ scenario = "Open"
    /\ recovery = "Ready"
    /\ nextEvent <= MaxEvents
    /\ eventKind' = [eventKind EXCEPT ![nextEvent] = "Output"]
    /\ ledger' = Append(ledger, nextEvent)
    /\ nextEvent' = nextEvent + 1
    /\ UNCHANGED <<scenario, recovery, acceptedInputs, acknowledgedOutputs,
                   cancelledOutputs, applied, forgotten, kv, revision,
                   interruptCount, job, lastCompletion>>

SubmitNext ==
    /\ scenario # "Closed"
    /\ recovery = "Ready"
    /\ ~job.active
    /\ Pending # <<>>
    /\ Len(kv) < KvCapacity
    /\ job' = [active |-> TRUE, event |-> Head(Pending), revision |-> revision]
    /\ UNCHANGED <<scenario, recovery, nextEvent, eventKind, ledger,
                   acceptedInputs, acknowledgedOutputs, cancelledOutputs,
                   applied, forgotten, kv, revision, interruptCount,
                   lastCompletion>>

FinishJob ==
    /\ job.active
    /\ LET canCommit == /\ recovery = "Ready"
                        /\ job.revision = revision
                        /\ job.event \in SeqSet(ledger)
                        /\ job.event \notin applied
       IN /\ applied' = IF canCommit THEN applied \cup {job.event} ELSE applied
          /\ kv' = IF canCommit THEN Append(kv, job.event) ELSE kv
          /\ lastCompletion' =
                [outcome |-> IF canCommit THEN "Committed" ELSE "Discarded",
                 jobRevision |-> job.revision,
                 observedRevision |-> revision,
                 observedRecovery |-> recovery]
    /\ job' = [job EXCEPT !.active = FALSE]
    /\ UNCHANGED <<scenario, recovery, nextEvent, eventKind, ledger,
                   acceptedInputs, acknowledgedOutputs, cancelledOutputs,
                   forgotten, revision, interruptCount>>

AcknowledgeOutput ==
    /\ scenario # "Closed"
    /\ recovery = "Ready"
    /\ LET unack == Keep(ledger, UnacknowledgedOutputs)
       IN /\ unack # <<>>
          /\ Head(unack) \in applied
          /\ acknowledgedOutputs' = acknowledgedOutputs \cup {Head(unack)}
    /\ UNCHANGED <<scenario, recovery, nextEvent, eventKind, ledger,
                   acceptedInputs, cancelledOutputs, applied, forgotten, kv,
                   revision, interruptCount, job, lastCompletion>>

Interrupt ==
    /\ scenario = "Open"
    /\ recovery = "Ready"
    /\ interruptCount < MaxInterrupts
    /\ UnacknowledgedOutputs # {}
    /\ LET removed == UnacknowledgedOutputs
       IN /\ ledger' = Keep(ledger, SeqSet(ledger) \ removed)
          /\ applied' = applied \ removed
          /\ cancelledOutputs' = cancelledOutputs \cup removed
    /\ recovery' = "Recovering"
    /\ revision' = revision + 1
    /\ interruptCount' = interruptCount + 1
    /\ UNCHANGED <<scenario, nextEvent, eventKind, acceptedInputs,
                   acknowledgedOutputs, forgotten, kv, job, lastCompletion>>

(***************************************************************************
 Evict a NAMED old event from physical KV while preserving the system prefix
 and at least one recent event. The durable ledger is retained for replay.
 Pruning changes revision and goes through the same writer-fence barrier.
 With KvCapacity > 3, pruning can race an in-flight append and invalidate it.
***************************************************************************)
PruneKv ==
    /\ scenario # "Closed"
    /\ recovery = "Ready"
    /\ Len(kv) > 2
    /\ Pending # <<>>
    /\ forgotten' = forgotten \cup {kv[2]}
    /\ recovery' = "Recovering"
    /\ revision' = revision + 1
    /\ UNCHANGED <<scenario, nextEvent, eventKind, ledger, acceptedInputs,
                   acknowledgedOutputs, cancelledOutputs, applied, kv,
                   interruptCount, job, lastCompletion>>

Replay ==
    /\ recovery = "Recovering"
    /\ ~job.active
    /\ kv' = ExpectedKv
    /\ recovery' = "Ready"
    /\ UNCHANGED <<scenario, nextEvent, eventKind, ledger, acceptedInputs,
                   acknowledgedOutputs, cancelledOutputs, applied, forgotten,
                   revision, interruptCount, job, lastCompletion>>

CloseInput ==
    /\ scenario = "Open"
    /\ scenario' = "Closing"
    /\ UNCHANGED <<recovery, nextEvent, eventKind, ledger, acceptedInputs,
                   acknowledgedOutputs, cancelledOutputs, applied, forgotten,
                   kv, revision, interruptCount, job, lastCompletion>>

CompleteScenario ==
    /\ scenario = "Closing"
    /\ recovery = "Ready"
    /\ ~job.active
    /\ Pending = <<>>
    /\ UnacknowledgedOutputs = {}
    /\ scenario' = "Closed"
    /\ UNCHANGED <<recovery, nextEvent, eventKind, ledger, acceptedInputs,
                   acknowledgedOutputs, cancelledOutputs, applied, forgotten,
                   kv, revision, interruptCount, job, lastCompletion>>

Terminal == /\ scenario = "Closed"
            /\ UNCHANGED vars

Next == \/ AcceptInput
        \/ ProposeOutput
        \/ SubmitNext
        \/ FinishJob
        \/ AcknowledgeOutput
        \/ Interrupt
        \/ PruneKv
        \/ Replay
        \/ CloseInput
        \/ CompleteScenario
        \/ Terminal

RuntimeFairness ==
    /\ WF_vars(SubmitNext)
    /\ WF_vars(FinishJob)
    /\ WF_vars(AcknowledgeOutput)
    /\ WF_vars(PruneKv)
    /\ WF_vars(Replay)
    /\ WF_vars(CompleteScenario)

EnvironmentFairness == WF_vars(CloseInput)
Spec == Init /\ [][Next]_vars /\ RuntimeFairness /\ EnvironmentFairness

TypeOK ==
    /\ scenario \in {"Open", "Closing", "Closed"}
    /\ recovery \in {"Ready", "Recovering"}
    /\ nextEvent \in 1..(MaxEvents + 1)
    /\ eventKind \in [Events -> {"Unused", "Input", "Output"}]
    /\ ledger \in Seq(Events)
    /\ acceptedInputs \in Seq(Events)
    /\ Len(ledger) <= MaxEvents
    /\ Len(acceptedInputs) <= MaxEvents
    /\ acknowledgedOutputs \subseteq OutputEvents
    /\ cancelledOutputs \subseteq OutputEvents
    /\ applied \subseteq SeqSet(ledger)
    /\ forgotten \subseteq IssuedEvents
    /\ kv \in Seq(Events \cup {SystemPrefix})
    /\ revision \in 0..MaxRevision
    /\ interruptCount \in 0..MaxInterrupts
    /\ job \in [active : BOOLEAN, event : (Events \cup {0}),
               revision : 0..MaxRevision]
    /\ lastCompletion \in [outcome : {"None", "Committed", "Discarded"},
                            jobRevision : 0..MaxRevision,
                            observedRevision : 0..MaxRevision,
                            observedRecovery : {"Ready", "Recovering"}]
    /\ job.active => job.event \in IssuedEvents

LedgerWellFormed ==
    /\ SeqSet(ledger) = InputEvents \cup (OutputEvents \ cancelledOutputs)
    /\ \A i, j \in 1..Len(ledger) : i < j => ledger[i] < ledger[j]
    /\ {e \in Events : eventKind[e] # "Unused"} = IssuedEvents
    /\ acknowledgedOutputs \cap cancelledOutputs = {}

AcceptedInputPreserved == Keep(ledger, InputEvents) = acceptedInputs

SystemPrefixPreserved ==
    /\ Len(kv) >= 1
    /\ kv[1] = SystemPrefix
    /\ \A i \in 2..Len(kv) : kv[i] \in IssuedEvents

KvCapacitySafe == Len(kv) <= KvCapacity
KvProjectionCorrect == recovery = "Ready" => kv = ExpectedKv
NoCancelledOutputInReadyKv ==
    recovery = "Ready" => SeqSet(kv) \cap cancelledOutputs = {}

NoStaleJobCommit ==
    lastCompletion.outcome = "Committed" =>
        lastCompletion.jobRevision = lastCompletion.observedRevision

NoCommitDuringRecovery ==
    lastCompletion.outcome = "Committed" =>
        lastCompletion.observedRecovery = "Ready"

RevisionAccountsForInvalidation ==
    revision = interruptCount + Cardinality(forgotten)

ClosedIsQuiescent ==
    scenario = "Closed" => /\ recovery = "Ready"
                           /\ ~job.active
                           /\ Pending = <<>>
                           /\ UnacknowledgedOutputs = {}

RecoveryEventuallyReady == (recovery = "Recovering") ~> (recovery = "Ready")
AcceptedInputEventuallyApplied ==
    \A e \in Events : (e \in SeqSet(acceptedInputs)) ~> (e \in applied)
OutputEventuallyTerminal ==
    \A e \in Events : (e \in OutputEvents) ~>
        (e \in acknowledgedOutputs \cup cancelledOutputs)
ScenarioEventuallyCloses == <>(scenario = "Closed")

=============================================================================
