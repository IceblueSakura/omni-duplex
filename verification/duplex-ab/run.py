#!/usr/bin/env python3
"""Stock session vs staged session, same external caller, fixed-rate audio, no microphone."""
import argparse
import ctypes
import json
import math
import queue
import resource
import statistics
import subprocess
import sys
import threading
import time
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from measure_paced_audio import Usage
from verify_native_audio import check_audio, require

usage = ctypes.CDLL('/usr/lib/libproc.dylib').proc_pid_rusage

def prefix_snapshot(pid):
    info=Usage(); scale=(ctypes.c_uint32*2)()
    require(usage(pid,0,ctypes.byref(info))==0,'missing prefix resource sample')
    require(ctypes.CDLL(None).mach_timebase_info(ctypes.byref(scale))==0,'missing Mach timebase')
    return (info.user+info.system)*scale[0]/scale[1]*1e-9, info.footprint/2**20

def memory(pid):
    v = Usage()
    if usage(pid, 0, ctypes.byref(v)) != 0: return None  # already exited
    return v.footprint / 2**20

def cpu(who):
    r = resource.getrusage(who)
    return r.ru_utime + r.ru_stime

def p95(xs):
    return sorted(xs)[math.ceil(.95 * len(xs))-1]

def trial(label, a, side, cut, inputs, reference, *, staged_args=(), images=None, rolling_ledger=False):
    d = a.output / label; d.mkdir()
    stock = side == 'A'; n = len(inputs)
    if stock:
        cmd = [a.stock, a.model, reference, d/'run']
    else:
        cmd = [a.staged, '--session','ab',*staged_args,'--stream','--startup-listen','0','--model',a.model,
               '--reference',reference,'--output',d/'run']
        if rolling_ledger: cmd.append('--rolling-ledger')
    for i, f in enumerate(inputs, 1):
        cmd += [f] if stock else ['--input', f]
        if images and i in images: cmd += ['--image', images[i]]
    started = time.monotonic(); ready = None; granted = 0; can_send = False
    released=[]; decisions=[]; audio=[]; acks=[]; cuts=[]; samples=[]; closed=None
    prefix=None; delivered=0
    # In the pilot the stock model only spoke early. Use the common speaking
    # interval, not late silence or a backend-specific stage notification.
    breaks = [3.75,6.75] if cut else []
    q = queue.Queue(); last_sample = -1e9
    child_start = cpu(resource.RUSAGE_CHILDREN); host_start = cpu(resource.RUSAGE_SELF)
    with (d/'debug.log').open('wb') as log, (d/'events.ndjson').open('w') as trace, subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, cwd=d) as proc:
        def read():
            for line in proc.stdout: q.put((time.monotonic(), line))
            q.put((time.monotonic(), None))
        reader = threading.Thread(target=read); reader.start()
        def send(op):
            s = op if stock else json.dumps({'op':op, 'session':'ab'})
            proc.stdin.write((s+'\n').encode()); proc.stdin.flush()
        try:
            while True:
                t = time.monotonic()
                require(t-started < n+65, 'trial exceeded deadline')
                if ready is not None:
                    while len(released)<n and t>=ready+len(released)+1: released.append(t-ready)
                    if len(cuts)<len(breaks) and t>=ready+breaks[len(cuts)]:
                        cuts.append(t-ready); send('interrupt')
                    while (granted<len(released) and (stock or can_send) and
                           (not a.prefix or granted<6 or prefix is not None)):
                        send('next'); granted+=1; can_send=False
                if t-last_sample>=.20:
                    m=memory(proc.pid); last_sample=t
                    if m is not None:samples.append([t-started,m])
                try: received,raw=q.get(timeout=.005)
                except queue.Empty: continue
                if raw is None: break
                e=json.loads(raw); k=e['event']; trace.write(json.dumps({'t':received-started,**e})+'\n')
                if k=='ready':
                    ready=received
                    if a.prefix:prefix_cpu_start,_=prefix_snapshot(proc.pid)
                elif k=='awaiting_input':
                    require(e['id']==granted+1,'bad staged file request'); can_send=True
                elif k=='decision':
                    require(not decisions or e['id']>decisions[-1][1]['id'],'out-of-order decision'); decisions.append((received-ready,e))
                elif k=='interrupted':acks.append(received-ready)
                elif k=='audio': audio.append((received-ready,e)); delivered+=e['frames']
                elif k=='closed':closed=e
                elif k in ('error','rejected'):raise RuntimeError(str(e))
                if a.prefix and prefix is None and len(decisions)==6 and delivered>=116160:
                    require(granted==6 and delivered==116160,'not the calibrated six-input prefix')
                    cpu_now,mib=prefix_snapshot(proc.pid)
                    prefix=dict(cpu_s=cpu_now-prefix_cpu_start,footprint_mib=mib,
                                latency_s=received-ready-released[0],frames=delivered,
                                decisions=[(v['decision'],v['text']) for _,v in decisions])
            status=proc.wait(timeout=4)
            require(status==0 and closed,f'worker exit={status}, closed={closed}')
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            reader.join(); proc.stdin.close()
    worker_cpu=cpu(resource.RUSAGE_CHILDREN)-child_start; host_cpu=cpu(resource.RUSAGE_SELF)-host_start
    require(granted==n and ready and audio and len(acks)==len(breaks),'incomplete trial')
    if stock: require(any(e['nonzero'] for _,e in audio),'silent upstream callback')
    else:
        require(check_audio(d/'run/reply.wav')==sum(e['frames'] for _,e in audio),'WAV mismatch')
        if rolling_ledger:
            require(closed['committed']==closed['admitted']==n,'incomplete rolling ledger')
            require(not (d/'run/runtime.ndjson').exists() and not (d/'run/runtime.cfg').exists(),'rolling ledger wrote TLC files')
        else:
            # Stale-epoch LLM completions are not exposed as UI decisions. Check the ledger independently.
            with (d/'run/runtime.ndjson').open() as f:
                for line in f: pass
            s=json.loads(line)['state']; require(s['committed']==s['admitted']==n and s['life']=='Closed','incomplete ledger')
    require(len(decisions)==n or (not stock and cut),'missing decisions')
    lag=[t-released[e['id']-1] for t,e in decisions]; speaks=sum(e['decision']=='Speak' for _,e in decisions)
    mem=[m for t,m in samples if t>=ready-started+5]; recovery=[next((t-c for t,e in audio if t>c),None) for c in acks]
    own=[t-released[e['id']-1] for t,e in audio if 'id' in e]
    cumulative=0; first_five=None
    for t,e in audio:
        cumulative+=e['frames']
        if cumulative>=5*24000:
            first_five=t-released[0];break
    row=dict(side=side,cut=cut,n=n,ready_s=ready-started,decision_count=len(decisions),speak=speaks,
        text_chars=sum(len(e['text']) for _,e in decisions),audio_s=sum(e['frames'] for _,e in audio)/24000,
        pcm_chunks=len(audio),first_pcm_s=audio[0][0]-released[0],five_seconds_pcm_s=first_five,last_pcm_from_last_release_s=audio[-1][0]-released[-1],
        decision_p50_s=statistics.median(lag),decision_p95_s=p95(lag),decision_max_s=max(lag),
        pcm_own_p95_s=p95(own) if own else None,remaining_s=received-ready-released[-1],
        pending_decisions_peak=max(i+1-sum(t<=r for t,e in decisions) for i,r in enumerate(released)) if len(decisions)==n else None,
        peak_mib=max(m for _,m in samples),steady_mib=statistics.median(mem),worker_cpu_s=worker_cpu,host_cpu_s=host_cpu,
        release_jitter_max_ms=max(abs(r-i-1) for i,r in enumerate(released))*1000,
        ack_ms=[1000*(v-c) for v,c in zip(acks,cuts)],next_pcm_after_ack_s=recovery,cut_times_s=cuts)
    (d/'resources.json').write_text(json.dumps(samples)); (d/'result.json').write_text(json.dumps(row,indent=2)+'\n')
    if a.prefix:
        require(prefix is not None,'matching PCM prefix not reached')
        (d/'prefix.json').write_text(json.dumps(prefix,indent=2)+'\n')
    print(label, json.dumps(row),flush=True)

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('output','stock','staged','model','upstream'):p.add_argument('--'+k,type=Path,required=True)
    p.add_argument('--rounds',type=int,default=5);p.add_argument('--units',type=int,choices=[8,60],default=60)
    p.add_argument('--from-round',type=int,default=1,help='continue at a new pair in an existing output directory')
    p.add_argument('--prefix',action='store_true',help='8-unit uncut follow-up: hold unit 7 until 4.84 s PCM and 6 decisions; sample worker CPU')
    a=p.parse_args()
    if not 1 <= a.from_round <= a.rounds:p.error('invalid pair range')
    if a.prefix and a.units!=8:p.error('--prefix requires --units 8')
    for k in ('output','stock','staged','model','upstream'): setattr(a,k,getattr(a,k).resolve())
    assets=a.upstream/'tools/omni/assets';silence=a.output/'silence.wav'
    if a.from_round==1:
        a.output.mkdir()
        with wave.open(str(silence),'wb') as w:
            w.setparams((1,2,16000,0,'NONE','not compressed'));w.writeframes(bytes(32000))
    else:
        with wave.open(str(silence),'rb') as w:
            require(w.getframerate()==16000 and w.readframes(w.getnframes())==bytes(32000),'unexpected silence fixture')
    sources=([assets/f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in (0,1)]+[silence]*10)*5
    failures=[]
    for r in range(a.from_round,a.rounds+1):
        for cut in ((False,) if a.prefix else (False,True)):
            for side in ('AB' if (r+cut)%2 else 'BA'):
                label=f'{r:02}-{side}-'+('cut' if cut else 'plain')
                try:trial(label,a,side,cut,sources[:a.units],assets/'default_ref_audio/default_ref_audio.wav')
                except (RuntimeError, BrokenPipeError, subprocess.TimeoutExpired) as exc:
                    (a.output/label/'failure.json').write_text(json.dumps({'reason':str(exc)})+'\n')
                    print(label,'FAILED:',exc,flush=True);failures.append(label)
    if failures:sys.exit('Failed sessions: '+', '.join(failures))
