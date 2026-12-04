#!/usr/bin/env python3
"""Localize the deterministic audio-only divergence; time and memory here are not benchmarks."""
import argparse
import array
import itertools
import json
import math
import os
import struct
import wave
from pathlib import Path

from run import trial


def difference(left, right, kind):
    a = sorted(left.glob(kind + '-*.bin')); b = sorted(right.glob(kind + '-*.bin'))
    if not a or not b: raise RuntimeError(f'missing {kind} probe: {left}, {right}')
    result = {'counts':[len(a),len(b)], 'first_unequal_zero_based':None}
    for i,(x,y) in enumerate(itertools.zip_longest(a,b)):
        if not x or not y:
            result.update(first_unequal_zero_based=i, unequal_length=True); break
        u,v=x.read_bytes(),y.read_bytes()
        if u==v:continue
        result['first_unequal_zero_based']=i
        if kind=='token':result['ids']=[struct.unpack('=i',p)[0] for p in (u,v)]
        elif len(u)==len(v):
            delta=[s-t for s,t in zip(array.array('f',u),array.array('f',v))]
            result.update(elements=len(delta), max_abs=max(map(abs,delta)), rms=math.sqrt(sum(z*z for z in delta)/len(delta)))
        break
    return result


def decisions(d):
    rows=map(json.loads,(d/'events.ndjson').read_text().splitlines())
    return [(e['id'],e['decision'],e['text']) for e in rows if e['event']=='decision']


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('output','libs','stock','staged','model','upstream'):p.add_argument('--'+k,type=Path,required=True)
    a=p.parse_args(); a.prefix=False
    for k in ('output','libs','stock','staged','model','upstream'):setattr(a,k,getattr(a,k).resolve())
    a.output.mkdir(); assets=a.upstream/'tools/omni/assets'; quiet=a.output/'silence.wav'
    with wave.open(str(quiet),'wb') as f:
        f.setparams((1,2,16000,0,'NONE','not compressed')); f.writeframes(bytes(32000))
    inputs=[assets/f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in (0,1)]+[quiet]*10
    ref=assets/'default_ref_audio/default_ref_audio.wav'
    for label,side,lib in [('fused','A','stock'),('staged','B','staged'),('split','A','stock')]:
        os.environ['DYLD_LIBRARY_PATH']=str(a.libs/lib)
        if label=='split':os.environ['AB_SPLIT_PREFILL']='1'
        else:os.environ.pop('AB_SPLIT_PREFILL',None)
        trial(label,a,side,False,inputs,ref)
    comparisons={}
    for x,y in [('fused','staged'),('fused','split'),('split','staged')]:
        l,r=a.output/x,a.output/y
        v={kind:difference(l,r,kind) for kind in ('apm','logits','token','hidden')}
        v['first_decision_or_text_difference_id']=next((s[0] for s,t in zip(decisions(l),decisions(r),strict=True) if s!=t),None)
        comparisons[f'{x}_vs_{y}']=v
    (a.output/'differences.json').write_text(json.dumps(comparisons,indent=2,allow_nan=False)+'\n')
    print(json.dumps(comparisons,indent=2,allow_nan=False))
