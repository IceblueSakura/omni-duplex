--------------------------- MODULE OmniDuplexRuntime ---------------------------
EXTENDS Integers, Sequences, FiniteSets

\* Protocol model, not a tensor/real-time model. One session and one owner per
\* stateful backend stage. Each input unit abstracts a prefill + bounded decode
\* transaction, producing at most one abstract speech block. StreamingBoundaries
\* refines the block/turn/window distinction; KvInterleave models KV recovery.
\* The models have documented interface contracts, not a proved composition.

CONSTANTS NumInputs, NumSlots, InputCapacity, AudioCapacity, MaxJobs,
          InterruptBudget, SuspendBudget, AllowFaults

ASSUME /\ NumInputs \in Nat \ {0}
       /\ NumSlots \in Nat \ {0}
       /\ InputCapacity \in Nat \ {0}
       /\ AudioCapacity \in Nat \ {0}
       /\ MaxJobs \in Nat \ {0}
       /\ InterruptBudget \in Nat
       /\ SuspendBudget \in Nat
       /\ AllowFaults \in BOOLEAN

Inputs == 1..NumInputs
Slots == 1..NumSlots
Stages == {"Encode", "LLM", "TTS", "T2W"}
Lives == {"Uninit", "Active", "Draining", "Suspended", "Closing",
          "Closed", "Failed", "Quarantined"}
InputStates == {"Absent", "Queued", "Encoding", "Encoded", "LLM", "Done", "Aborted"}
ChunkStates == {"None", "Hidden", "TTS", "Tokens", "T2W", "Ready",
                "Queued", "RenderPending", "Rendered", "Cancelled", "Buffered"}
LiveChunks == {"Hidden", "TTS", "Tokens", "T2W", "Ready", "Queued", "RenderPending"}
SlotStates == {"Free", "LLM", "Hidden", "TTS", "Tokens", "T2W", "Ready", "Retiring"}
TerminalLives == {"Closed", "Failed", "Quarantined"}
EpochBound == 3 + InterruptBudget + SuspendBudget

VARIABLES s, evt
vars == <<s, evt>>

Event(kind, id, detail) == [kind |-> kind, id |-> id, detail |-> detail]
JobsOf(stage) == {j \in s.jobs : j.stage = stage}
Refs(slot) == {j \in s.jobs : j.slot = slot}
OutstandingInputs == {f \in Inputs : s.input[f] \in {"Queued", "Encoding", "Encoded", "LLM"}}
FreeSlots == {p \in Slots : s.slotState[p] = "Free"}
MinId(xs) == CHOOSE x \in xs : \A y \in xs : x <= y
QueuedInputs == {f \in Inputs : s.input[f] = "Queued"}
HiddenChunks == {f \in Inputs : s.chunk[f] = "Hidden" /\ s.chunkEpoch[f] = s.epoch}
TokenChunks == {f \in Inputs : s.chunk[f] = "Tokens" /\ s.chunkEpoch[f] = s.epoch}
OwnerSlot(f) == CHOOSE p \in Slots : s.slotOwner[p] = f

NewJob(stage, id, slot, lease) ==
    [stage |-> stage, id |-> id, epoch |-> s.epoch,
     slot |-> slot, lease |-> lease, gate |-> s.life]

CancelledChunks == [f \in Inputs |->
    IF s.chunk[f] \in LiveChunks THEN "Cancelled" ELSE s.chunk[f]]
RetiredSlots == [p \in Slots |->
    IF s.slotState[p] = "Free" THEN "Free" ELSE "Retiring"]
AbortUnstarted == [f \in Inputs |->
    IF s.input[f] \in {"Queued", "Encoded"} THEN "Aborted" ELSE s.input[f]]

Quiescent == /\ s.jobs = {}
             /\ \A p \in Slots : s.slotState[p] = "Free"
             /\ s.audioQ = <<>>
             /\ s.renderPending = 0

Init ==
    /\ s = [life |-> "Uninit", phase |-> "Listening", epoch |-> 0,
             interrupts |-> 0, suspends |-> 0, admitted |-> 0, committed |-> 0,
             input |-> [f \in Inputs |-> "Absent"],
             chunk |-> [f \in Inputs |-> "None"],
             chunkEpoch |-> [f \in Inputs |-> 0],
             slotState |-> [p \in Slots |-> "Free"],
             slotOwner |-> [p \in Slots |-> 0],
             slotLease |-> [p \in Slots |-> 0],
             jobs |-> {}, audioQ |-> <<>>, renderPending |-> 0,
             published |-> <<>>, rendered |-> <<>>,
             dispatchCursor |-> 1, stopReason |-> "None"]
    /\ evt = Event("Init", 0, "")

InitSystem ==
    /\ s.life = "Uninit"
    /\ s' = [s EXCEPT !.life = "Active", !.epoch = 1]
    /\ evt' = Event("InitSystem", 0, "")

AdmitInput ==
    /\ s.life = "Active"
    /\ s.admitted < NumInputs
    /\ s.chunk[s.admitted+1] = "None"
    /\ Cardinality(OutstandingInputs) < InputCapacity
    /\ LET f == s.admitted + 1
       IN /\ s' = [s EXCEPT !.admitted = f, !.input[f] = "Queued"]
          /\ evt' = Event("AdmitInput", f, "")

\* Output-only EOF record. Does not invent another input or touch LLM KV.
SealSpeech ==
    /\ s.life = "Active" /\ s.phase = "Speaking" /\ Quiescent
    /\ s.admitted > 0 /\ s.admitted = s.committed /\ s.admitted < NumInputs
    /\ LET f == s.admitted+1
           p == MinId(FreeSlots)
       IN /\ s.chunk[f] = "None"
          /\ s' = [s EXCEPT !.chunk[f] = "Hidden", !.chunkEpoch[f] = s.epoch,
                      !.slotOwner[p] = f, !.slotState[p] = "Hidden", !.slotLease[p] = @+1,
                      !.phase = "Listening"]
          /\ evt' = Event("SealSpeech", f, "")

\* Round-robin chooses among READY backend stages. WF(Dispatch) is a scheduler
\* assumption; selection order is implemented here rather than assuming that
\* a perpetually competing queue magically receives service.
ReadyStage(k) ==
    /\ s.life = "Active"
    /\ Cardinality(s.jobs) < MaxJobs
    /\ CASE k = 1 -> QueuedInputs # {} /\ JobsOf("Encode") = {}
         [] k = 2 -> /\ s.committed < s.admitted
                      /\ s.input[s.committed + 1] = "Encoded"
                      /\ JobsOf("LLM") = {} /\ FreeSlots # {}
         [] k = 3 -> HiddenChunks # {} /\ JobsOf("TTS") = {}
         [] k = 4 -> TokenChunks # {} /\ JobsOf("T2W") = {}
         [] OTHER -> FALSE

ReadyStages == {k \in 1..4 : ReadyStage(k)}
Distance(k) == (k - s.dispatchCursor + 4) % 4
SelectedStage == IF ReadyStages = {} THEN 0
                 ELSE CHOOSE k \in ReadyStages :
                      \A other \in ReadyStages : Distance(k) <= Distance(other)

StartEncode ==
    /\ SelectedStage = 1
    /\ LET f == MinId(QueuedInputs)
           j == NewJob("Encode", f, 0, 0)
       IN /\ s' = [s EXCEPT !.input[f] = "Encoding",
                    !.jobs = @ \cup {j}, !.dispatchCursor = 2]
          /\ evt' = Event("StartEncode", f, "")

StartLlm ==
    /\ SelectedStage = 2
    /\ LET f == s.committed + 1
           p == MinId(FreeSlots)
           lease == s.slotLease[p] + 1
           j == NewJob("LLM", f, p, lease)
       IN /\ s' = [s EXCEPT !.input[f] = "LLM", !.jobs = @ \cup {j},
                    !.slotOwner[p] = f, !.slotLease[p] = lease,
                    !.slotState[p] = "LLM", !.dispatchCursor = 3]
          /\ evt' = Event("StartLlm", f, "")

StartTts ==
    /\ SelectedStage = 3
    /\ LET f == MinId(HiddenChunks)
           p == OwnerSlot(f)
           j == NewJob("TTS", f, p, s.slotLease[p])
       IN /\ s' = [s EXCEPT !.chunk[f] = "TTS", !.slotState[p] = "TTS",
                    !.jobs = @ \cup {j}, !.dispatchCursor = 4]
          /\ evt' = Event("StartTts", f, "")

StartT2w ==
    /\ SelectedStage = 4
    /\ LET f == MinId(TokenChunks)
           p == OwnerSlot(f)
           j == NewJob("T2W", f, p, s.slotLease[p])
       IN /\ s' = [s EXCEPT !.chunk[f] = "T2W", !.slotState[p] = "T2W",
                    !.jobs = @ \cup {j}, !.dispatchCursor = 1]
          /\ evt' = Event("StartT2w", f, "")

Dispatch == StartEncode \/ StartLlm \/ StartTts \/ StartT2w

CompleteEncode ==
    /\ s.life # "Quarantined"
    /\ \E j \in JobsOf("Encode") :
        /\ s' = [s EXCEPT !.jobs = @ \ {j},
                 !.input[j.id] = IF s.life = "Closing" THEN "Aborted" ELSE "Encoded"]
        /\ evt' = Event("CompleteEncode", j.id, "")

CompleteLlm ==
    /\ s.life # "Quarantined"
    /\ \E j \in JobsOf("LLM"), decision \in {"Speak", "Listen", "ListenWithTail"} :
        LET live == s.life = "Active" /\ j.epoch = s.epoch
            emit == live /\ decision # "Listen"
            closing == s.life = "Closing"
        IN /\ s' = [s EXCEPT !.jobs = @ \ {j},
                     !.input[j.id] = IF closing THEN "Aborted" ELSE "Done",
                     !.committed = IF closing THEN @ ELSE j.id,
                     !.chunk[j.id] = IF emit THEN "Hidden" ELSE "None",
                     !.chunkEpoch[j.id] = IF emit THEN j.epoch ELSE 0,
                     !.slotState[j.slot] = IF emit THEN "Hidden" ELSE "Retiring",
                     !.phase = IF live THEN
                                    (IF decision = "Speak" THEN "Speaking" ELSE "Listening")
                                ELSE @]
           /\ evt' = Event("CompleteLlm", j.id, decision)

CompleteTts ==
    /\ s.life # "Quarantined"
    /\ \E j \in JobsOf("TTS") :
        LET live == s.life = "Active" /\ j.epoch = s.epoch
        IN /\ s' = [s EXCEPT !.jobs = @ \ {j},
                     !.chunk[j.id] = IF live THEN "Tokens" ELSE "Cancelled",
                     !.slotState[j.slot] = IF live THEN "Tokens" ELSE "Retiring"]
           /\ evt' = Event("CompleteTts", j.id, "")

CompleteT2w ==
    /\ s.life # "Quarantined"
    /\ \E j \in JobsOf("T2W"), hasPcm \in BOOLEAN :
        LET live == s.life = "Active" /\ j.epoch = s.epoch
            ready == live /\ hasPcm
        IN /\ s' = [s EXCEPT !.jobs = @ \ {j},
                     !.chunk[j.id] = IF ~live THEN "Cancelled" ELSE IF ready THEN "Ready" ELSE "Buffered",
                     !.chunkEpoch[j.id] = IF live /\ ~ready THEN 0 ELSE @,
                     !.slotState[j.slot] = IF ready THEN "Ready" ELSE "Retiring"]
           /\ evt' = Event("CompleteT2w", j.id, IF hasPcm THEN "" ELSE "Buffered")

\* Publish transfers PCM to independently-owned, bounded audio storage. The
\* retired slot represents intermediate GPU resources, NOT an aliased PCM buffer.
PublishAudio ==
    /\ s.life = "Active"
    /\ Len(s.audioQ) < AudioCapacity
    /\ \E f \in Inputs :
        /\ s.chunk[f] = "Ready" /\ s.chunkEpoch[f] = s.epoch
        /\ \A earlier \in 1..(f-1) :
              s.chunkEpoch[earlier] = s.epoch =>
              s.chunk[earlier] \notin {"Hidden", "TTS", "Tokens", "T2W", "Ready"}
        /\ LET p == OwnerSlot(f)
           IN /\ s' = [s EXCEPT !.chunk[f] = "Queued", !.audioQ = Append(@, f),
                        !.slotState[p] = "Retiring",
                        !.published = Append(@, [id |-> f,
                            producedEpoch |-> s.chunkEpoch[f], acceptedEpoch |-> s.epoch])]
              /\ evt' = Event("PublishAudio", f, "")

ReclaimSlot ==
    /\ s.life # "Quarantined"
    /\ \E p \in Slots :
        /\ s.slotState[p] = "Retiring"
        /\ Refs(p) = {}
        /\ s' = [s EXCEPT !.slotState[p] = "Free", !.slotOwner[p] = 0]
        /\ evt' = Event("ReclaimSlot", p, "")

\* Splitting dequeue and commit exposes an interrupt BETWEEN the two. The
\* acceptance point is CommitRender, not the earlier read of the queue head.
BeginRender ==
    /\ s.life # "Quarantined"
    /\ s.renderPending = 0 /\ Len(s.audioQ) > 0
    /\ LET f == Head(s.audioQ)
       IN /\ s' = [s EXCEPT !.audioQ = Tail(@), !.renderPending = f,
                    !.chunk[f] = IF @ = "Cancelled" THEN @ ELSE "RenderPending"]
          /\ evt' = Event("BeginRender", f, "")

CommitRender ==
    /\ s.life # "Quarantined"
    /\ s.renderPending # 0
    /\ LET f == s.renderPending
           live == s.life = "Active" /\ s.chunkEpoch[f] = s.epoch
                   /\ s.chunk[f] = "RenderPending"
       IN /\ s' = [s EXCEPT !.renderPending = 0,
                    !.chunk[f] = IF live THEN "Rendered" ELSE "Cancelled",
                    !.rendered = IF live THEN Append(@, [id |-> f,
                       producedEpoch |-> s.chunkEpoch[f], acceptedEpoch |-> s.epoch]) ELSE @]
          /\ evt' = Event("CommitRender", f, IF live THEN "Accept" ELSE "Drop")

UserInterrupt ==
    /\ s.life = "Active" /\ s.interrupts < InterruptBudget
    /\ s' = [s EXCEPT !.epoch = @ + 1, !.interrupts = @ + 1,
             !.phase = "Listening", !.chunk = CancelledChunks, !.slotState = RetiredSlots]
    /\ evt' = Event("UserInterrupt", 0, "")

BeginSuspend ==
    /\ s.life = "Active" /\ s.suspends < SuspendBudget
    /\ s' = [s EXCEPT !.life = "Draining", !.epoch = @ + 1,
             !.suspends = @ + 1, !.phase = "Listening",
             !.chunk = CancelledChunks, !.slotState = RetiredSlots]
    /\ evt' = Event("BeginSuspend", 0, "")

CompleteSuspend ==
    /\ s.life = "Draining" /\ Quiescent
    /\ s' = [s EXCEPT !.life = "Suspended"]
    /\ evt' = Event("CompleteSuspend", 0, "")

Resume ==
    /\ s.life = "Suspended"
    /\ s' = [s EXCEPT !.life = "Active"]
    /\ evt' = Event("Resume", 0, "")

CloseBody(reason) ==
    /\ s' = [s EXCEPT !.life = "Closing", !.stopReason = reason,
             !.epoch = @ + 1, !.phase = "Listening", !.input = AbortUnstarted,
             !.chunk = CancelledChunks, !.slotState = RetiredSlots]

RequestClose ==
    /\ s.life \in {"Active", "Draining", "Suspended"}
    /\ CloseBody("Close")
    /\ evt' = Event("RequestClose", 0, "")

\* Finite input and disturbance budgets are explicit SCENARIO bounds. Exhaustion
\* reaches a normal terminal state; no artificial epoch guard disables cleanup.
FinishScenario ==
    /\ s.life = "Active"
    /\ IF s.admitted = NumInputs THEN TRUE ELSE s.chunk[s.admitted+1] \in {"Rendered", "Buffered", "Cancelled"}
    /\ \A f \in 1..s.admitted : s.input[f] = "Done" /\ s.chunk[f] \notin LiveChunks
    /\ Quiescent
    /\ CloseBody("Close")
    /\ evt' = Event("FinishScenario", 0, "")

ReportFault ==
    /\ AllowFaults
    /\ s.life \in {"Active", "Draining", "Suspended", "Closing"}
    /\ s.stopReason # "Fault"
    /\ CloseBody("Fault")
    /\ evt' = Event("ReportFault", 0, "")

CompleteClose ==
    /\ s.life = "Closing" /\ Quiescent
    /\ s' = [s EXCEPT !.life = IF s.stopReason = "Fault" THEN "Failed" ELSE "Closed"]
    /\ evt' = Event("CompleteClose", 0, "")

\* Timeout is an external event, not a proof of a deadline. Unknown device work
\* is quarantined with its leases intact. No "timeout therefore free" transition.
Quarantine ==
    /\ AllowFaults /\ s.life \in {"Draining", "Closing"} /\ s.jobs # {}
    /\ s' = [s EXCEPT !.life = "Quarantined", !.stopReason = "Fault",
             !.input = [f \in Inputs |->
                 IF s.input[f] \in {"Absent", "Done", "Aborted"} THEN s.input[f] ELSE "Aborted"]]
    /\ evt' = Event("Quarantine", 0, "")

TerminalStutter == /\ s.life \in TerminalLives /\ UNCHANGED vars

Next == InitSystem \/ AdmitInput \/ SealSpeech \/ Dispatch
        \/ CompleteEncode \/ CompleteLlm \/ CompleteTts \/ CompleteT2w
        \/ PublishAudio \/ ReclaimSlot \/ BeginRender \/ CommitRender
        \/ UserInterrupt \/ BeginSuspend \/ CompleteSuspend \/ Resume
        \/ RequestClose \/ FinishScenario \/ ReportFault \/ CompleteClose
        \/ Quarantine \/ TerminalStutter

Fairness == /\ WF_vars(InitSystem) /\ WF_vars(AdmitInput) /\ WF_vars(Dispatch)
            /\ WF_vars(CompleteEncode) /\ WF_vars(CompleteLlm)
            /\ WF_vars(CompleteTts) /\ WF_vars(CompleteT2w)
            /\ WF_vars(PublishAudio) /\ WF_vars(ReclaimSlot)
            /\ WF_vars(BeginRender) /\ WF_vars(CommitRender)
            /\ WF_vars(CompleteSuspend) /\ WF_vars(Resume)
            /\ WF_vars(FinishScenario) /\ WF_vars(CompleteClose)

SafetySpec == Init /\ [][Next]_vars
Spec == SafetySpec /\ Fairness

TypeOK ==
    /\ s.life \in Lives /\ s.phase \in {"Listening", "Speaking"}
    /\ s.epoch \in 0..EpochBound
    /\ s.interrupts \in 0..InterruptBudget /\ s.suspends \in 0..SuspendBudget
    /\ s.admitted \in 0..NumInputs /\ s.committed \in 0..s.admitted
    /\ s.input \in [Inputs -> InputStates] /\ s.chunk \in [Inputs -> ChunkStates]
    /\ s.chunkEpoch \in [Inputs -> 0..EpochBound]
    /\ s.slotState \in [Slots -> SlotStates] /\ s.slotOwner \in [Slots -> 0..NumInputs]
    /\ s.slotLease \in [Slots -> 0..NumInputs]
    /\ s.jobs \subseteq [stage : Stages, id : Inputs, epoch : 0..EpochBound,
                         slot : 0..NumSlots, lease : 0..NumInputs, gate : Lives]
    /\ s.audioQ \in Seq(Inputs) /\ s.renderPending \in 0..NumInputs
    /\ s.published \in Seq([id : Inputs, producedEpoch : 0..EpochBound, acceptedEpoch : 0..EpochBound])
    /\ s.rendered \in Seq([id : Inputs, producedEpoch : 0..EpochBound, acceptedEpoch : 0..EpochBound])
    /\ s.dispatchCursor \in 1..4 /\ s.stopReason \in {"None", "Close", "Fault"}
    /\ evt \in [kind : STRING, id : Nat, detail : STRING]

InputLedgerSafe ==
    /\ \A f \in Inputs : (f <= s.admitted) <=> (s.input[f] # "Absent")
    /\ \A f \in Inputs : (f <= s.committed) <=> (s.input[f] = "Done")
    /\ Cardinality(OutstandingInputs) <= InputCapacity

SingleContextOwner ==
    /\ \A stage \in Stages : Cardinality(JobsOf(stage)) <= 1
    /\ \A j \in JobsOf("LLM") : j.id = s.committed + 1

JobCapacitySafe == Cardinality(s.jobs) <= MaxJobs
SubmissionGateSafe == \A j \in s.jobs : j.gate = "Active"

LeaseSafety ==
    /\ \A p \in Slots : (s.slotState[p] = "Free") <=> (s.slotOwner[p] = 0)
    /\ \A j \in s.jobs :
        j.slot # 0 => /\ s.slotState[j.slot] # "Free"
                     /\ s.slotOwner[j.slot] = j.id
                     /\ s.slotLease[j.slot] = j.lease
    /\ \A a, b \in s.jobs : (a.slot # 0 /\ a.slot = b.slot) => a = b
    /\ \A p, q \in Slots :
        (s.slotOwner[p] # 0 /\ s.slotOwner[p] = s.slotOwner[q]) => p = q

StageOwnershipSafe ==
    /\ \A f \in Inputs :
        s.chunk[f] \in {"Hidden", "TTS", "Tokens", "T2W", "Ready"} =>
        \E p \in Slots : s.slotOwner[p] = f /\ s.slotState[p] = s.chunk[f]
    /\ \A j \in s.jobs : j.stage = "Encode" <=> j.slot = 0

AudioQueueSafe ==
    /\ Len(s.audioQ) <= AudioCapacity
    /\ \A i \in 1..Len(s.audioQ) : s.chunk[s.audioQ[i]] \in {"Queued", "Cancelled"}
    /\ \A i, j \in 1..Len(s.audioQ) : i < j => s.audioQ[i] < s.audioQ[j]
    /\ s.renderPending # 0 =>
         /\ s.chunk[s.renderPending] \in {"RenderPending", "Cancelled"}
         /\ \A i \in 1..Len(s.audioQ) : s.renderPending < s.audioQ[i]

NoStalePublication == \A i \in 1..Len(s.published) :
    s.published[i].producedEpoch = s.published[i].acceptedEpoch
NoStaleRender == \A i \in 1..Len(s.rendered) :
    s.rendered[i].producedEpoch = s.rendered[i].acceptedEpoch
BufferedIsNotPublishable == \A f \in Inputs : s.chunk[f] = "Buffered" =>
    /\ s.chunkEpoch[f] = 0
    /\ \A i \in 1..Len(s.published) : s.published[i].id # f
OrderedExactlyOnceRender ==
    /\ \A i, j \in 1..Len(s.rendered) : i < j => s.rendered[i].id < s.rendered[j].id
    /\ \A i \in 1..Len(s.rendered) : s.chunk[s.rendered[i].id] = "Rendered"

SuspendedAndStoppedSafe == s.life \in {"Suspended", "Closed", "Failed"} => Quiescent
TerminalInputsSettled == s.life \in TerminalLives =>
    \A f \in 1..s.admitted : s.input[f] \in {"Done", "Aborted"}

Safety == /\ TypeOK /\ InputLedgerSafe /\ SingleContextOwner /\ JobCapacitySafe
          /\ SubmissionGateSafe /\ LeaseSafety /\ StageOwnershipSafe /\ AudioQueueSafe
          /\ NoStalePublication /\ NoStaleRender /\ BufferedIsNotPublishable /\ OrderedExactlyOnceRender
          /\ SuspendedAndStoppedSafe /\ TerminalInputsSettled

AcceptedInputEventuallySettles == \A f \in Inputs :
    (s.input[f] # "Absent") ~> (s.input[f] \in {"Done", "Aborted"})
OutputEventuallySettles == \A f \in Inputs :
    (s.chunk[f] \in LiveChunks) ~> (s.chunk[f] \in {"Rendered", "Cancelled", "Buffered"})
LeaseEventuallyReturns == \A p \in Slots :
    (s.slotOwner[p] # 0) ~> (s.slotOwner[p] = 0 \/ s.life = "Quarantined")
DrainEventuallySettles == (s.life = "Draining") ~>
    (s.life \in {"Suspended", "Closed", "Failed", "Quarantined"})
CloseEventuallySettles == (s.life = "Closing") ~> (s.life \in TerminalLives)
ScenarioTerminates == <> (s.life \in TerminalLives)

\* Full projected state for strict trace replay. Runtime-only diagnostics do not
\* belong here; future implementations must document their abstraction map.
Snapshot == [state |-> s, event |-> evt]
=============================================================================
