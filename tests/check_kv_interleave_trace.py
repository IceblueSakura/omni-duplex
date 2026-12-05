#!/usr/bin/env python3
"""Replay the bounded C++ ledger traces in the unchanged KvInterleave model."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


SPECS = Path(__file__).resolve().parents[1] / 'formal/specs'
FIELDS = ('scenario', 'recovery', 'ledger', 'acceptedInputs', 'acknowledgedOutputs', 'cancelledOutputs',
          'applied', 'forgotten', 'kv', 'revision', 'interruptCount', 'job', 'lastCompletion')
ACTIONS = ('AcceptInput', 'ProposeOutput', 'SubmitNext', 'FinishJob', 'AcknowledgeOutput', 'Interrupt',
           'PruneKv', 'Replay', 'CloseInput', 'CompleteScenario')
# TLC explores only matching transitions. TraceNotComplete must fail exactly
# at the end; a dead-end on a C++/TLA mismatch is not a successful replay.
TLA = r'''---- MODULE KvTraceCheck ----
EXTENDS KvInterleave
VARIABLE pos

Trace == {trace}
Snapshot == [{fields}]
Action(a) == {actions}
TraceInit == /\ Init /\ pos = 1 /\ Snapshot = Trace[pos].state
TraceNext == /\ pos < Len(Trace)
             /\ Action(Trace[pos + 1].action)
             /\ pos' = pos + 1
             /\ Snapshot' = Trace[pos'].state
TraceSpec == TraceInit /\ [][TraceNext]_<<vars,pos>>
TraceNotComplete == pos < Len(Trace)
====
'''


def check(case, trace, jar, root):
    root.mkdir()
    shutil.copyfile(SPECS / 'KvInterleave.tla', root / 'KvInterleave.tla')
    (root / 'KvTraceCheck.tla').write_text(TLA.format(
        trace=trace, fields=', '.join(f'{field} |-> {field}' for field in FIELDS),
        actions='\n    '.join(f'\\/ /\\ a = "{action}" /\\ {action}' for action in ACTIONS)), encoding='utf-8')
    suffix = '_extended' if case == 'extended' else ''
    config = (SPECS / f'KvInterleave{suffix}.cfg').read_text(encoding='utf-8').split('PROPERTIES')[0]
    # Fairness pertains to exhaustive model checking, not a finite trace.
    (root / 'KvTraceCheck.cfg').write_text(config.replace('SPECIFICATION Spec', 'SPECIFICATION TraceSpec')
                                          + 'INVARIANT TraceNotComplete\nCHECK_DEADLOCK FALSE\n', encoding='utf-8')
    result = subprocess.run(['java', '-cp', str(jar), 'tlc2.TLC', '-workers', '1', 'KvTraceCheck'],
                            cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=60)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('probe', type=Path, help='built omni_kv_interleave_tests binary')
    parser.add_argument('--jar', type=Path, default=os.environ.get('TLA2TOOLS_JAR'))
    args = parser.parse_args()
    if not args.jar or not args.jar.is_file():
        parser.error('set TLA2TOOLS_JAR or pass --jar')
    with TemporaryDirectory(prefix='omni-kv-trace-') as scratch:
        root = Path(scratch)
        for case in ('default', 'extended'):
            trace = subprocess.check_output([args.probe.resolve(), '--trace', case], text=True)
            result = check(case, trace, args.jar.resolve(), root / case)
            if not result.returncode or 'Error: Invariant TraceNotComplete is violated.' not in result.stdout:
                raise SystemExit(result.stdout + f'FAIL {case}: TLC did not replay the entire C++ trace')
            print(f'PASS {case}: all {trace.count("[action |->")} C++ snapshots replayed by TLC')
            if case == 'extended':
                # Demonstrate rejection of an impossible observed revision, not
                # merely acceptance because the prefix up to it was reachable.
                wrong = trace.replace('revision |-> 1, interruptCount', 'revision |-> 99, interruptCount', 1)
                result = check(case, wrong, args.jar.resolve(), root / 'bad-revision')
                if wrong == trace or result.returncode or 'Model checking completed. No error has been found.' not in result.stdout:
                    raise SystemExit(result.stdout + 'FAIL: wrong revision was not rejected as a truncated trace')
                print('PASS extended mutation: TLC rejected a snapshot with an impossible revision')


if __name__ == '__main__':
    main()
