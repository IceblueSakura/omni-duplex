------------------------- MODULE StreamingBoundaries -------------------------
EXTENDS Naturals, Sequences, FiniteSets, TLC

(***************************************************************************
 A finite companion model for the boundaries hidden by a runtime's abstract
 "speech block": input unit -> condition chunks -> acoustic chunks -> windows.

 This is a protocol model, not an acoustic/numerical model. Token IDs below are
 increasing abstract positions within a speech turn. CHUNK/LOOKAHEAD model the
 coverage rule of a sliding window; real upstream values 25/3 are intentionally
 reduced in the TLC configuration. The first CHUNK positions of a normal window
 become covered; LOOKAHEAD positions remain for a later window. A final window
 covers the complete remaining tail, including a tail shorter than CHUNK.

 Composition contract:
 * One session; sequential speech turns; a turn can contain multiple input
   units, and an input unit can contain multiple condition chunks. Only units
   yielding speech are expanded here; zero-output LISTEN units are handled by
   the main runtime model.
 * TTS and T2W observe accepted chunks in order. The main runtime must provide
   this ordering and must suppress stale in-flight completions before admission
   into these queues. Device fences/slot ownership are outside this model.
 * Natural LISTEN at a completed input-unit boundary seals speech production
   for this turn. CloseTurn later enqueues an ordered flush marker when there
   is queue capacity. Neither action increments epoch or discards old output.
   Sealing this speech turn does not stop microphone/video capture in the main
   runtime; units in this companion model denote speech-producing work only.
 * Interrupt invalidates the current turn and pending synthesis. Already queued
   PCM remains physically queued until DropStale; it can never be played later.
 * NextTurn waits until prior queued output has settled. Overlapping turns and
   precise PCM-to-text/KV alignment are deliberately outside this small model.
 ***************************************************************************)

CONSTANTS MaxTurns, UnitsPerTurn, ConditionsPerUnit, TokensPerCondition,
          Chunk, Lookahead, CondCap, AcousticCap, PcmCap, MaxEpoch

ASSUME /\ MaxTurns \in Nat \ {0}
       /\ UnitsPerTurn \in Nat \ {0}
       /\ ConditionsPerUnit \in Nat \ {0}
       /\ TokensPerCondition \in Nat \ {0}
       /\ Chunk \in Nat \ {0}
       /\ Lookahead \in Nat
       /\ CondCap \in Nat \ {0}
       /\ AcousticCap \in Nat
       /\ AcousticCap >= 2
       /\ PcmCap \in Nat \ {0}
       /\ MaxEpoch \in Nat

Turns == 1..MaxTurns
Epochs == 0..MaxEpoch
MaxTokens == UnitsPerTurn * ConditionsPerUnit * TokensPerCondition
TokenIds == 1..MaxTokens
WindowSize == Chunk + Lookahead
Terminal == {"Finished", "Cancelled"}

Positions(n) == [i \in 1..n |-> i]
Slice(s, a, b) == IF a > b THEN <<>> ELSE SubSeq(s, a, b)

RECURSIVE FlattenTokens(_)
FlattenTokens(s) ==
    IF Len(s) = 0 THEN <<>>
    ELSE Head(s).tokens \o FlattenTokens(Tail(s))

CondRecord == [kind : {"condition", "turn_end"},
               turn : Turns, epoch : Epochs,
               unit : 0..UnitsPerTurn, part : 0..ConditionsPerUnit,
               count : 0..TokensPerCondition]
AcousticRecord == [kind : {"data", "chunk_end", "turn_end"},
                   turn : Turns, epoch : Epochs, tokens : Seq(TokenIds)]
WindowRecord == [tokens : Seq(TokenIds), final : BOOLEAN]
PcmRecord == [turn : Turns, epoch : Epochs, number : 1..(MaxTokens + 1),
              tokens : Seq(TokenIds), final : BOOLEAN]
PlayRecord == [number : 1..(MaxTokens + 1), tokens : Seq(TokenIds),
               final : BOOLEAN, emitEpoch : Epochs, playEpoch : Epochs]

VARIABLES epoch, turn, turnState, turnEpoch, phase,
          unit, unitOpen, part, conditionQ, acousticQ, buffer, eosSeen,
          produced, windows, pcmQ, played

vars == <<epoch, turn, turnState, turnEpoch, phase,
          unit, unitOpen, part, conditionQ, acousticQ, buffer, eosSeen,
          produced, windows, pcmQ, played>>

Init ==
    /\ epoch = 0
    /\ turn = 1
    /\ turnState = [t \in Turns |-> IF t = 1 THEN "Open" ELSE "Unused"]
    /\ turnEpoch = [t \in Turns |-> 0]
    /\ phase = "Speaking"
    /\ unit = 0
    /\ unitOpen = FALSE
    /\ part = 0
    /\ conditionQ = <<>>
    /\ acousticQ = <<>>
    /\ buffer = <<>>
    /\ eosSeen = FALSE
    /\ produced = [t \in Turns |-> 0]
    /\ windows = [t \in Turns |-> <<>>]
    /\ pcmQ = <<>>
    /\ played = [t \in Turns |-> <<>>]

BeginUnit ==
    /\ turnState[turn] = "Open"
    /\ phase = "Speaking"
    /\ ~unitOpen
    /\ unit < UnitsPerTurn
    /\ unit' = unit + 1
    /\ unitOpen' = TRUE
    /\ part' = 0
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, conditionQ,
                    acousticQ, buffer, eosSeen, produced, windows, pcmQ, played>>

SubmitCondition ==
    /\ turnState[turn] = "Open"
    /\ phase = "Speaking"
    /\ unitOpen
    /\ part < ConditionsPerUnit
    /\ Len(conditionQ) < CondCap
    /\ \E n \in 1..TokensPerCondition:
           conditionQ' = Append(conditionQ,
               [kind |-> "condition", turn |-> turn, epoch |-> epoch,
                unit |-> unit, part |-> part + 1, count |-> n])
    /\ part' = part + 1
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    acousticQ, buffer, eosSeen, produced, windows, pcmQ, played>>

EndUnit ==
    /\ turnState[turn] = "Open"
    /\ unitOpen
    /\ part > 0
    /\ unitOpen' = FALSE
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, part,
                    conditionQ, acousticQ, buffer, eosSeen, produced,
                    windows, pcmQ, played>>

NaturalListen ==
    /\ turnState[turn] = "Open"
    /\ phase = "Speaking"
    /\ ~unitOpen
    /\ unit > 0
    /\ phase' = "Listening"
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, unit, unitOpen, part,
                    conditionQ, acousticQ, buffer, eosSeen, produced,
                    windows, pcmQ, played>>

CloseTurn ==
    /\ turnState[turn] = "Open"
    /\ unit > 0
    /\ ~unitOpen
    /\ Len(conditionQ) < CondCap
    /\ conditionQ' = Append(conditionQ,
           [kind |-> "turn_end", turn |-> turn, epoch |-> epoch,
            unit |-> 0, part |-> 0, count |-> 0])
    /\ turnState' = [turnState EXCEPT ![turn] = "Closing"]
    /\ UNCHANGED <<epoch, turn, turnEpoch, phase, unit, unitOpen, part,
                    acousticQ, buffer, eosSeen, produced, windows, pcmQ, played>>

SynthesizeCondition ==
    /\ Len(conditionQ) > 0
    /\ Head(conditionQ).kind = "condition"
    /\ Len(acousticQ) + 2 <= AcousticCap
    /\ LET c == Head(conditionQ)
           ts == [i \in 1..c.count |-> produced[c.turn] + i]
       IN /\ acousticQ' = acousticQ \o
                  <<[kind |-> "data", turn |-> c.turn,
                     epoch |-> c.epoch, tokens |-> ts],
                    [kind |-> "chunk_end", turn |-> c.turn,
                     epoch |-> c.epoch, tokens |-> <<>>]>>
          /\ produced' = [produced EXCEPT ![c.turn] = @ + c.count]
    /\ conditionQ' = Tail(conditionQ)
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, buffer, eosSeen, windows, pcmQ, played>>

SynthesizeTurnEnd ==
    /\ Len(conditionQ) > 0
    /\ Head(conditionQ).kind = "turn_end"
    /\ Len(acousticQ) < AcousticCap
    /\ LET c == Head(conditionQ)
       IN acousticQ' = Append(acousticQ,
              [kind |-> "turn_end", turn |-> c.turn,
               epoch |-> c.epoch, tokens |-> <<>>])
    /\ conditionQ' = Tail(conditionQ)
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, buffer, eosSeen, produced, windows, pcmQ, played>>

TakeAudioData ==
    /\ Len(acousticQ) > 0
    /\ Head(acousticQ).kind = "data"
    /\ buffer' = buffer \o Head(acousticQ).tokens
    /\ acousticQ' = Tail(acousticQ)
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, eosSeen, produced, windows, pcmQ, played>>

TakeChunkEnd ==
    /\ Len(acousticQ) > 0
    /\ Head(acousticQ).kind = "chunk_end"
    /\ acousticQ' = Tail(acousticQ)
    \* A normal condition chunk boundary never clears the overlap/tail state.
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, buffer, eosSeen, produced, windows,
                    pcmQ, played>>

TakeTurnEnd ==
    /\ Len(acousticQ) > 0
    /\ Head(acousticQ).kind = "turn_end"
    /\ acousticQ' = Tail(acousticQ)
    /\ eosSeen' = TRUE
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, buffer, produced, windows, pcmQ, played>>

EmitWindow ==
    /\ turnState[turn] \in {"Open", "Closing"}
    /\ Len(buffer) >= WindowSize
    /\ (~eosSeen \/ Len(buffer) > WindowSize)
    /\ Len(pcmQ) < PcmCap
    /\ LET ts == Slice(buffer, 1, Chunk)
           w == [tokens |-> ts, final |-> FALSE]
       IN /\ windows' = [windows EXCEPT ![turn] = Append(@, w)]
          /\ pcmQ' = Append(pcmQ,
                 [turn |-> turn, epoch |-> turnEpoch[turn],
                  number |-> Len(windows[turn]) + 1,
                  tokens |-> ts, final |-> FALSE])
    /\ buffer' = Slice(buffer, Chunk + 1, Len(buffer))
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, acousticQ, eosSeen, produced, played>>

FlushTail ==
    /\ turnState[turn] = "Closing"
    /\ eosSeen
    /\ Len(buffer) <= WindowSize
    /\ Len(pcmQ) < PcmCap
    /\ windows' = [windows EXCEPT ![turn] =
           Append(@, [tokens |-> buffer, final |-> TRUE])]
    /\ pcmQ' = Append(pcmQ,
           [turn |-> turn, epoch |-> turnEpoch[turn],
            number |-> Len(windows[turn]) + 1,
            tokens |-> buffer, final |-> TRUE])
    /\ buffer' = <<>>
    /\ turnState' = [turnState EXCEPT ![turn] = "Finished"]
    /\ UNCHANGED <<epoch, turn, turnEpoch, phase, unit, unitOpen, part,
                    conditionQ, acousticQ, eosSeen, produced, played>>

PlayCurrent ==
    /\ Len(pcmQ) > 0
    /\ Head(pcmQ).epoch = epoch
    /\ LET p == Head(pcmQ)
       IN played' = [played EXCEPT ![p.turn] = Append(@,
              [number |-> p.number, tokens |-> p.tokens, final |-> p.final,
               emitEpoch |-> p.epoch, playEpoch |-> epoch])]
    /\ pcmQ' = Tail(pcmQ)
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, acousticQ, buffer, eosSeen,
                    produced, windows>>

DropStale ==
    /\ Len(pcmQ) > 0
    /\ Head(pcmQ).epoch # epoch
    /\ pcmQ' = Tail(pcmQ)
    /\ UNCHANGED <<epoch, turn, turnState, turnEpoch, phase, unit, unitOpen,
                    part, conditionQ, acousticQ, buffer, eosSeen,
                    produced, windows, played>>

Interrupt ==
    /\ epoch < MaxEpoch
    /\ (turnState[turn] \in {"Open", "Closing"} \/ Len(pcmQ) > 0)
    /\ epoch' = epoch + 1
    /\ turnState' = [turnState EXCEPT ![turn] = "Cancelled"]
    /\ phase' = "Listening"
    /\ unitOpen' = FALSE
    /\ conditionQ' = <<>>
    /\ acousticQ' = <<>>
    /\ buffer' = <<>>
    /\ eosSeen' = FALSE
    \* Deliberately keep pcmQ: stale delivery must be rejected at consumption.
    /\ UNCHANGED <<turn, turnEpoch, unit, part, produced, windows, pcmQ, played>>

NextTurn ==
    /\ turn < MaxTurns
    /\ turnState[turn] \in Terminal
    /\ pcmQ = <<>>
    /\ turn' = turn + 1
    /\ turnState' = [turnState EXCEPT ![turn + 1] = "Open"]
    /\ turnEpoch' = [turnEpoch EXCEPT ![turn + 1] = epoch]
    /\ phase' = "Speaking"
    /\ unit' = 0
    /\ unitOpen' = FALSE
    /\ part' = 0
    /\ eosSeen' = FALSE
    /\ UNCHANGED <<epoch, conditionQ, acousticQ, buffer, produced,
                    windows, pcmQ, played>>

Settled ==
    /\ \A t \in Turns : turnState[t] \in Terminal
    /\ conditionQ = <<>>
    /\ acousticQ = <<>>
    /\ buffer = <<>>
    /\ pcmQ = <<>>

Quiescent == Settled /\ UNCHANGED vars

Next == BeginUnit \/ SubmitCondition \/ EndUnit \/ NaturalListen \/ CloseTurn
        \/ SynthesizeCondition \/ SynthesizeTurnEnd
        \/ TakeAudioData \/ TakeChunkEnd \/ TakeTurnEnd
        \/ EmitWindow \/ FlushTail \/ PlayCurrent \/ DropStale
        \/ Interrupt \/ NextTurn \/ Quiescent

Fairness ==
    /\ WF_vars(BeginUnit)
    /\ WF_vars(SubmitCondition)
    /\ WF_vars(EndUnit)
    /\ WF_vars(CloseTurn)
    /\ WF_vars(SynthesizeCondition)
    /\ WF_vars(SynthesizeTurnEnd)
    /\ WF_vars(TakeAudioData)
    /\ WF_vars(TakeChunkEnd)
    /\ WF_vars(TakeTurnEnd)
    /\ WF_vars(EmitWindow)
    /\ WF_vars(FlushTail)
    /\ WF_vars(PlayCurrent)
    /\ WF_vars(DropStale)
    /\ WF_vars(NextTurn)

Spec == Init /\ [][Next]_vars /\ Fairness

TypeOK ==
    /\ epoch \in Epochs
    /\ turn \in Turns
    /\ turnState \in [Turns -> {"Unused", "Open", "Closing", "Finished", "Cancelled"}]
    /\ turnEpoch \in [Turns -> Epochs]
    /\ phase \in {"Speaking", "Listening"}
    /\ unit \in 0..UnitsPerTurn
    /\ unitOpen \in BOOLEAN
    /\ part \in 0..ConditionsPerUnit
    /\ conditionQ \in Seq(CondRecord)
    /\ acousticQ \in Seq(AcousticRecord)
    /\ buffer \in Seq(TokenIds)
    /\ eosSeen \in BOOLEAN
    /\ produced \in [Turns -> 0..MaxTokens]
    /\ windows \in [Turns -> Seq(WindowRecord)]
    /\ pcmQ \in Seq(PcmRecord)
    /\ played \in [Turns -> Seq(PlayRecord)]

BoundedQueues ==
    /\ Len(conditionQ) <= CondCap
    /\ Len(acousticQ) <= AcousticCap
    /\ Len(pcmQ) <= PcmCap
    /\ Len(buffer) <= MaxTokens

BoundaryIdentity ==
    /\ (phase = "Listening" => ~unitOpen)
    /\ \A i \in 1..Len(conditionQ):
           /\ conditionQ[i].turn = turn
           /\ conditionQ[i].epoch = turnEpoch[turn]
           /\ conditionQ[i].epoch = epoch
           /\ (conditionQ[i].kind = "condition" =>
                 conditionQ[i].unit > 0 /\ conditionQ[i].part > 0)
           /\ (conditionQ[i].kind = "turn_end" => i = Len(conditionQ))
    /\ \A i \in 1..(Len(conditionQ) - 1):
           (conditionQ[i].kind = "condition" /\
            conditionQ[i + 1].kind = "condition") =>
               (conditionQ[i].unit < conditionQ[i + 1].unit \/
                (conditionQ[i].unit = conditionQ[i + 1].unit /\
                 conditionQ[i].part < conditionQ[i + 1].part))
    /\ \A i \in 1..Len(acousticQ):
           /\ acousticQ[i].turn = turn
           /\ acousticQ[i].epoch = turnEpoch[turn]
           /\ acousticQ[i].epoch = epoch
           /\ (acousticQ[i].kind = "turn_end" => i = Len(acousticQ))

\* Loss/duplication at a normal chunk boundary violates this conservation law.
StreamConservation ==
    turnState[turn] \in {"Open", "Closing"} =>
        FlattenTokens(windows[turn]) \o buffer \o FlattenTokens(acousticQ)
            = Positions(produced[turn])

CoverageAndFlush ==
    \A t \in Turns:
        LET covered == FlattenTokens(windows[t])
            finals == {i \in 1..Len(windows[t]) : windows[t][i].final}
        IN /\ covered = Positions(Len(covered))
           /\ Len(covered) <= produced[t]
           /\ Cardinality(finals) <= 1
           /\ (Cardinality(finals) = 1 =>
                  /\ windows[t][Len(windows[t])].final
                  /\ Len(covered) = produced[t])
           /\ (turnState[t] = "Finished" => Cardinality(finals) = 1)

PlaybackSafety ==
    \A t \in Turns:
        /\ Len(played[t]) <= Len(windows[t])
        /\ \A i \in 1..Len(played[t]):
               /\ played[t][i].number = i
               /\ played[t][i].tokens = windows[t][i].tokens
               /\ played[t][i].final = windows[t][i].final
               /\ played[t][i].emitEpoch = turnEpoch[t]
               /\ played[t][i].emitEpoch = played[t][i].playEpoch

TurnTermination ==
    \A t \in Turns:
        (turnState[t] \in {"Open", "Closing"}) ~>
            (turnState[t] \in Terminal)

ListenEventuallyCloses ==
    \A t \in Turns:
        (turn = t /\ phase = "Listening" /\ turnState[t] = "Open") ~>
            (turnState[t] \in {"Closing", "Finished", "Cancelled"})

OutputSettlement ==
    \A t \in Turns:
        (turnState[t] = "Finished") ~>
            (Len(played[t]) = Len(windows[t]) \/ turnState[t] = "Cancelled")

EventualSettlement == <>Settled

=============================================================================
