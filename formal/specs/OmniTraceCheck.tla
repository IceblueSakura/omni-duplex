---------------------------- MODULE OmniTraceCheck ----------------------------
EXTENDS OmniDuplexRuntime, TraceData

\* TraceData is generated from strictly typed NDJSON by scripts/check_trace.py.
\* Every entry is the COMPLETE Snapshot, including the action's event record.
VARIABLE pos

TraceInit == /\ pos = 1
             /\ Init
             /\ Snapshot = Trace[1]

TraceNext == /\ pos < Len(Trace)
             /\ Next
             /\ pos' = pos + 1
             /\ Snapshot' = Trace[pos']

TraceSpec == TraceInit /\ [][TraceNext]_<<vars, pos>>

\* The wrapper expects THIS invariant to fail, after checking Safety first.
\* Its counterexample witnesses a path that consumes the entire finite trace.
\* A dead-end before the last entry is NOT acceptance.
TraceNotComplete == pos < Len(Trace)

=============================================================================
