#!/usr/bin/env python3
"""Collect a complete 5-pair run. Preserve per-session values, not only group medians."""
import json
import statistics
import sys
from pathlib import Path


def collect(root):
    runs = []
    for pair in range(1, 6):
        for mode in ('plain', 'cut'):
            prefix = []
            for side in 'AB':
                d = root / f'{pair:02}-{side}-{mode}'
                events = [json.loads(s) for s in (d/'events.ndjson').read_text().splitlines()]
                if (d/'failure.json').exists():
                    runs.append(dict(pair=pair,side=side,cut=mode=='cut',success=False,
                        **json.loads((d/'failure.json').read_text()),
                        decisions_before_failure=sum(e['event']=='decision' for e in events),
                        acknowledgements_before_failure=sum(e['event']=='interrupted' for e in events)))
                    continue
                row = json.loads((d/'result.json').read_text())
                memory = json.loads((d/'resources.json').read_text())
                start = next(e['t'] for e in events if e['event']=='ready')
                decisions = [e for e in events if e['event']=='decision']
                audio = [e for e in events if e['event']=='audio']
                assert row['side']==side and row['cut']==(mode=='cut') and row['n']==60
                assert sum(e['frames'] for e in audio)==round(row['audio_s']*24000)
                peak = max(memory,key=lambda x:x[1]);row['peak_from_ready_s']=peak[0]-start
                row['during_feed_peak_mib']=max(m for t,m in memory if 1 <= t-start <= 60)
                row['last_audio_id_if_known']=audio[-1].get('id')
                row['first_audio_time_s']=audio[0]['t']-start
                row['last_audio_time_s']=audio[-1]['t']-start
                if mode=='plain':
                    # Both paths produce the same 1st 6 decisions on the pilot. Verify before using this slice.
                    prefix.append([(e['id'], e['decision'], e['text']) for e in decisions[:6]])
                    samples=0
                    for e in audio:
                        samples+=e['frames']
                        if samples>=116160:  # 0.84 s + 4 one-second windows = 4.84 s
                            row['prefix_4p84_s']=e['t']-start-1; break
                    row['prefix_last_decision_s']=decisions[5]['t']-start-6
                else:
                    # Upstream carries no frame/epoch on the PCM callback. Never label it fresh speech.
                    if side=='B':
                        epoch=1
                        for e in events:
                            if e['event']=='interrupted':epoch=e['epoch']
                            elif e['event']=='audio':assert e['epoch']==epoch
                runs.append(dict(pair=pair,success=True,**row))
            if len(prefix)==2:
                equal=prefix[0]==prefix[1]
                for row in runs[-2:]:row['first_six_decisions_equal']=equal
    return runs


if __name__=='__main__':
    rows=collect(Path(sys.argv[1])); Path(sys.argv[2]).write_text(json.dumps(rows,indent=2)+'\n')
    for cut in (False,True):
        print('cut' if cut else 'plain', 'median [min,max] for five trials')
        for key in ('ready_s','first_pcm_s','five_seconds_pcm_s','prefix_4p84_s','prefix_last_decision_s',
                    'decision_p95_s','pending_decisions_peak','worker_cpu_s','host_cpu_s',
                    'steady_mib','during_feed_peak_mib','peak_mib','peak_from_ready_s','audio_s','speak',
                    'text_chars','last_audio_time_s','remaining_s','release_jitter_max_ms'):
            def display(side):
                vals=[r.get(key) for r in rows if r['cut']==cut and r['side']==side and r['success']]
                if not vals or any(v is None for v in vals):return 'n/a'
                return f'{statistics.median(vals):.3f} [{min(vals):.3f},{max(vals):.3f}]'
            print(key,display('A'),display('B'))
