#!/usr/bin/env python3
"""60 s fixed-arrival macOS baseline through the Swift host; no microphone or speaker."""
import argparse
import asyncio
import ctypes
import json
import math
import statistics
import time
import wave
from pathlib import Path

from verify_native_audio import check_audio, require, snapshots


class Usage(ctypes.Structure):  # Darwin <sys/resource.h>: struct rusage_info_v0
    _fields_ = [('uuid', ctypes.c_uint8 * 16)] + [(k, ctypes.c_uint64) for k in
        ('user', 'system', 'idle', 'interrupt', 'pageins', 'wired', 'resident', 'footprint', 'start', 'exit')]


def sample_memory(pid):
    info = Usage()
    if proc_usage(pid, 0, ctypes.byref(info)) != 0:
        raise OSError(ctypes.get_errno(), 'proc_pid_rusage')
    return dict(rss_mib=info.resident / 2**20, footprint_mib=info.footprint / 2**20)


async def measure(a):
    root = a.output.resolve(); root.mkdir()
    assets = a.upstream.resolve() / 'tools/omni/assets'
    silence = root / 'silence.wav'
    with wave.open(str(silence), 'wb') as wav:
        wav.setparams((1, 2, 16000, 0, 'NONE', 'not compressed')); wav.writeframes(bytes(32000))
    speech = [assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in (0, 1)]
    inputs = (speech + [silence] * 10) * 5
    args = ['--stream', '--startup-listen', '0', '--model', str(a.model.resolve()), '--reference',
            str(assets / 'default_ref_audio/default_ref_audio.wav'), '--output', str(root / 'run')]
    for p in inputs:
        args += ['--input', str(p)]
    arrivals = asyncio.Queue()
    released, sent, audio, memory, cuts, acks = {}, {}, [], [], [], []
    peak_q = 0

    async def produce():
        nonlocal peak_q
        for i in range(1, 61):  # Absolute deadlines independent of model completion.
            await asyncio.sleep(max(0, start + i - time.monotonic()))
            released[i] = time.monotonic() - start
            arrivals.put_nowait(i)
            peak_q = max(peak_q, arrivals.qsize())
            memory.append(dict(t=released[i], **sample_memory(pid)))

    with (root / 'worker.log').open('wb') as log, (root / 'events.ndjson').open('w') as trace:
        proc = await asyncio.create_subprocess_exec(a.host.resolve(), a.worker.resolve(),
                stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=log)
        async def send(**fields):
            proc.stdin.write(json.dumps(fields).encode() + b'\n'); await proc.stdin.drain()
        producer = None
        try:
            launch = time.monotonic(); await send(op='start', args=args)
            async with asyncio.timeout(150):
                while line := await proc.stdout.readline():
                    e = json.loads(line); now = time.monotonic(); kind = e['event']
                    trace.write(json.dumps(dict(t=now-launch, **e)) + '\n')
                    if kind == 'started': pid, sid = e['pid'], e['session']
                    elif kind == 'ready':
                        start = now; memory.append(dict(t=0, **sample_memory(pid)))
                        producer = asyncio.create_task(produce())
                    elif kind == 'awaiting_input':
                        i = await arrivals.get(); require(e['id'] == i, 'file source out of order')
                        sent[i] = time.monotonic() - start; await send(op='next', session=sid)
                    elif kind == 'stage' and e['stage'] == 'T2W' and len(cuts) < 2 and e['id'] >= (13, 37)[len(cuts)]:
                        cuts.append(dict(id=e['id'], t=now-start)); await send(op='interrupt', session=sid)
                    elif kind == 'interrupted': acks.append(dict(epoch=e['epoch'], t=now-start))
                    elif kind == 'audio':
                        require(e['epoch'] == 1 + len(acks), 'stale PCM after interrupt acknowledgement')
                        audio.append(dict(id=e['id'], t=now-start, frames=e['frames']))
                    elif kind == 'outcome':
                        require(e['result'] == 'closed', str(e)); break
                    elif kind in ('error', 'host_error', 'rejected'): raise RuntimeError(str(e))
                else: raise RuntimeError('unexpected host EOF')
                await producer
        finally:
            if producer and not producer.done():
                producer.cancel(); await asyncio.gather(producer, return_exceptions=True)
            proc.stdin.close()
            try: await asyncio.wait_for(proc.wait(), 4)
            except asyncio.TimeoutError:
                proc.kill(); await proc.wait(); raise
        require(proc.returncode == 0, 'host exit failure')
    state = snapshots(root / 'run')[-1]['state']
    require(len(sent) == state['committed'] == state['admitted'] == 60 and state['life'] == 'Closed', 'input loss')
    require(len(acks) == len(cuts) == 2 and all(c['id'] not in {x['id'] for x in audio} for c in cuts), 'interrupt coverage')
    frames = check_audio(root / 'run/reply.wav'); require(frames == sum(x['frames'] for x in audio), 'frame mismatch')
    delays = sorted(x['t'] - released[x['id']] for x in audio)
    waits = [sent[i]-released[i] for i in sent]
    result = dict(ready_s=start-launch, inputs=60, audio_blocks=len(audio), frames=frames,
        peak_waiting_units=peak_q, max_admission_wait_s=max(waits), last_admission_wait_s=waits[-1],
        max_source_lateness_s=max(released[i]-i for i in released), first_audio_id=audio[0]['id'],
        first_release_to_first_pcm_s=audio[0]['t']-released[1], pcm_from_own_release_s=dict(
            median=statistics.median(delays), p95=delays[math.ceil(.95*len(delays))-1], max=max(delays)),
        finish_after_last_release_s=now-start-released[60], interrupts=cuts,
        interrupt_ack_ms=[1000*(a['t']-c['t']) for c,a in zip(cuts,acks)], memory=memory)
    (root / 'metrics.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps({k:v for k,v in result.items() if k!='memory'}, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new evidence directory')
    parser.add_argument('--upstream', type=Path, required=True)
    parser.add_argument('--model', type=Path, required=True)
    parser.add_argument('--host', type=Path, default='build/session-host/debug/omni-session-host')
    parser.add_argument('--worker', type=Path, default='build/native/omni_audio_run')
    args = parser.parse_args()
    proc_usage = ctypes.CDLL('/usr/lib/libproc.dylib', use_errno=True).proc_pid_rusage
    asyncio.run(measure(args))
