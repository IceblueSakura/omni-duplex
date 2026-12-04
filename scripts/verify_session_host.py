#!/usr/bin/env python3
"""Drive one persistent Swift host, exercising actual child processes and WAV ranges."""
import argparse
import asyncio
import json
import os
from pathlib import Path
import signal
import sys
import time
import wave

from verify_native_audio import replay, require, snapshots


class Client:
    def __init__(self, proc, root, model, ref, inputs, fixture):
        self.proc, self.root = proc, root
        self.base = ['--stream', '--startup-listen', '0', '--model', str(model), '--reference', str(ref)]
        for path in inputs:
            self.base.extend(['--input', str(path)])
        if fixture:
            self.base.append('--play')  # The link-time fixture has no physical devices.
        self.seen = set()
        self.id = None

    async def write(self, obj):
        self.proc.stdin.write(json.dumps(obj).encode() + b'\n')
        await self.proc.stdin.drain()

    async def event(self, kind, **match):
        async def read():
            while True:
                data = await self.proc.stdout.readline()
                require(data, f'host exited waiting for {kind}')
                e = json.loads(data)
                if e['event'] == 'started':
                    require(e['session'] not in self.seen, 'reused process session identity')
                    self.seen.add(e['session']); self.id, self.pid = e['session'], e['pid']
                if e['event'] != 'host_error':
                    require(e.get('session') == self.id, f'event from stale session: {e}')
                self.events.append(e)
                if e['event'] == 'audio':
                    offset, frames = e['offset_frames'], e['frames']
                    require(frames > 0 and offset == self.frames, f'discontinuous audio range: {e}')
                    with wave.open(str(self.run / 'reply.wav')) as f:
                        require((f.getnchannels(), f.getsampwidth(), f.getframerate()) == (1, 2, 24000), 'wrong format')
                        f.setpos(offset)
                        require(len(f.readframes(frames)) == frames * 2, 'notified before WAV range was readable')
                    self.frames += frames
                if e['event'] == kind and all(e.get(k) == v for k, v in match.items()):
                    return e
                require(e['event'] not in ('outcome', 'host_error'), f'unexpected {e} waiting for {kind} {match}')
        return await asyncio.wait_for(read(), 90)

    async def start(self, label, *, fail=False, ready=True, inputs=None, worker_args=(), **timeouts):
        self.run = self.root / label
        self.events, self.frames = [], 0
        bad = ['--input', str(self.root / 'missing.wav')] if fail else []
        base = self.base if inputs is None else self.base[:self.base.index('--input')] + [arg for p in inputs for arg in ('--input', str(p))]
        await self.write(dict(op='start', args=[*base, *bad, *worker_args, '--output', str(self.run)], **timeouts))
        await self.event('started')
        if ready:
            await self.event('ready'); await self.event('awaiting_input', id=1)

    async def send(self, op, sid=None, **fields):
        await self.write(dict(op=op, session=sid or self.id, **fields))

    async def next_to_idle(self, next_id):
        await self.send('next'); await self.event('awaiting_input', id=next_id)

    async def outcome(self, result):
        event = await self.event('outcome', result=result)
        (self.root / f'{self.run.name}.events.ndjson').write_text(''.join(json.dumps(e, ensure_ascii=False) + '\n' for e in self.events))
        require(sum(e['event'] == 'outcome' for e in self.events) == 1, 'duplicate terminal outcome')
        print(f'PASS {self.run.name}: {result}, {self.frames} frames', flush=True)
        return event

    async def graceful(self, admitted, tails):
        closed = await self.event('closed', admitted=admitted)
        await self.outcome('closed')
        require(closed['frames'] == self.frames, 'recorded WAV length disagrees')
        rows = snapshots(self.run)
        state = rows[-1]['state']
        require(state['life'] == 'Closed' and not state['jobs']['$set'] and state['admitted'] == state['committed'] == admitted,
                'unclean finish or synthetic input')
        require(sum(r['event']['kind'] == 'SealSpeech' for r in rows) == tails, 'wrong number of explicit tails')
        for tail in (e for e in self.events if e['event'] == 'tail'):
            require(tail['id'] == admitted + 1 and any(e['event'] == 'audio' and e['id'] == tail['id'] and e['final']
                    for e in self.events), 'EOF tail was not delivered')


async def gated_cases(c):
    gate = c.root / 'hold.Load'; gate.touch()
    await c.start('startup-timeout', ready=False, startupTimeout=0.4)
    await c.write(dict(op='start', args=c.base)); await c.event('host_error', reason='busy')
    result = await c.outcome('forced'); require(result['reason'] == 'startup_timeout', 'no bound on loading')
    gate.unlink()
    for stage in ('Encode', 'LLM', 'TTS', 'T2W', 'render'):
        for command in ('finish', 'interrupt'):
            await c.start(f'{command}-{stage}')
            gate = c.run / f'hold.{stage}'; gate.touch()
            await c.send('next')
            if stage == 'render':
                await c.event('render_pending', id=1)
            else:
                await c.event('stage', stage=stage, id=1)
            await c.send(command)
            await c.event('finishing' if command == 'finish' else 'interrupted')
            gate.unlink()
            if command == 'finish':
                await c.graceful(1, 1)
                require(sum(e['event'] == 'audio' and e['final'] for e in c.events) == 1, 'tail not flushed exactly once')
            else:
                await c.event('awaiting_input', id=2)
                await c.next_to_idle(3)
                await c.send('finish'); await c.graceful(2, 1)
                after = c.events[next(i for i, e in enumerate(c.events) if e['event'] == 'interrupted') + 1:]
                cut, = map(int, (c.run / 'cut-offsets').read_text().splitlines())
                with (c.run / 'runtime.ndjson').open('rb') as trace:
                    trace.seek(cut)
                    require(json.loads(trace.readline())['event']['kind'] == 'UserInterrupt',
                            'playback invalidation did not precede the interrupt trace write')
                require(all(e['epoch'] == 2 for e in after if e['event'] in ('decision', 'audio')), 'stale text/PCM escaped')
                require(any(e['event'] == 'audio' and e['id'] == 2 for e in after), 'new epoch produced no reply')
            if stage == 'render':
                await asyncio.to_thread(replay, c.run)

    for command in ('finish', 'interrupt'):
        await c.start(f'overlap-{command}', worker_args=['--overlap-encode'])
        gate = c.run / 'hold.T2W'; gate.touch()
        await c.send('next'); await c.event('stage', stage='T2W', id=1)
        await c.event('awaiting_input', id=2)
        await c.send('next'); await c.event('stage', stage='Encode', id=2)
        # T2W cannot retire until the gate is released, even if Encode returns.
        state = snapshots(c.run)[-1]['state']
        require(len(state['jobs']['$set']) == 2, 'missing distinct in-flight T2W and Encode jobs')
        await c.send(command)
        await c.event('finishing' if command == 'finish' else 'interrupted')
        gate.unlink()
        if command == 'interrupt':
            await c.event('stage', stage='LLM', id=2, epoch=2)
            await c.event('audio', id=2, epoch=2)
            require(not any(e['event'] == 'audio' and e['id'] == 1 for e in c.events), 'old PCM escaped')
            await c.send('finish')
        await c.graceful(2, 1)  # preserve the admitted unit; finish cannot admit a third
        await asyncio.to_thread(replay, c.run)

    await c.start('suspend-encode', operationTimeout=0.5)
    gate = c.run / 'hold.Encode'; gate.touch()
    await c.send('next'); await c.event('stage', stage='Encode', id=1)
    await c.send('suspend'); await c.event('suspending', epoch=2)
    draining = snapshots(c.run)[-1]['state']
    require(draining['life'] == 'Draining' and len(draining['jobs']['$set']) == 1,
            'suspend must wait for the real Encode completion')
    gate.unlink()
    await c.event('suspended', epoch=2)
    paused = snapshots(c.run)[-1]['state']
    require(paused['life'] == 'Suspended' and not paused['jobs']['$set'] and paused['committed'] == 0,
            'Encode was not drained without discarding its embedding')
    await asyncio.sleep(0.65)  # deliberate idle past the old operation deadline
    await c.send('resume'); await c.event('resumed', epoch=2)
    await c.event('stage', stage='LLM', id=1, epoch=2)
    await c.event('awaiting_input', id=2)
    await c.send('finish'); await c.graceful(1, 1); await asyncio.to_thread(replay, c.run)

    await c.start('suspend-overlap', worker_args=['--overlap-encode'])
    gate = c.run / 'hold.T2W'; gate.touch()
    await c.send('next'); await c.event('stage', stage='T2W', id=1)
    await c.event('awaiting_input', id=2, prefetch=True)
    await c.send('next'); await c.event('stage', stage='Encode', id=2)
    await c.send('suspend'); await c.event('suspending', epoch=2)
    require(len(snapshots(c.run)[-1]['state']['jobs']['$set']) == 2, 'fixture did not suspend with two active stages')
    gate.unlink()
    await c.event('suspended', epoch=2)
    paused = snapshots(c.run)[-1]['state']
    require(paused['life'] == 'Suspended' and not paused['jobs']['$set'] and paused['admitted'] == 2
            and paused['committed'] == 1 and not c.frames, 'did not drain both jobs and suppress old PCM')
    await c.send('resume'); await c.event('resumed', epoch=2)
    await c.event('stage', stage='LLM', id=2, epoch=2)
    await c.event('awaiting_input', id=3)
    await c.send('finish'); await c.graceful(2, 1); await asyncio.to_thread(replay, c.run)

    await c.start('finish-suspended')
    await c.send('suspend'); await c.event('suspended', epoch=2)
    await c.send('finish'); await c.graceful(0, 0); await asyncio.to_thread(replay, c.run)

    await c.start('force-listen-toggle')
    await c.next_to_idle(2)
    await c.send('force_listen_on'); await c.event('interrupted', epoch=2)
    await c.event('force_listen', enabled=True, epoch=2)
    await c.send('force_listen_on'); await c.event('force_listen', enabled=True, epoch=2)
    await c.next_to_idle(3); await c.next_to_idle(4)
    await c.send('force_listen_off'); await c.event('force_listen', enabled=False, epoch=2)
    await c.next_to_idle(5)
    await c.send('finish'); await c.graceful(4, 1)
    decisions = [(e['id'], e['decision']) for e in c.events if e['event'] == 'decision']
    require(decisions == [(1, 'Speak'), (2, 'Listen'), (3, 'Listen'), (4, 'Speak')], 'Listen lock did not persist or release')
    require(not any(e['event'] == 'audio' and e['id'] in (2, 3) for e in c.events), 'forced Listen produced PCM')
    require(sum(e['event'] == 'interrupted' for e in c.events) == 1, 'repeated enable cancelled the epoch again')
    await asyncio.to_thread(replay, c.run)

    await c.start('overlap-worker-timeout', worker_args=['--overlap-encode'], operationTimeout=0.5)
    (c.run / 'hold.T2W').touch()
    await c.send('next'); await c.event('awaiting_input', id=2, prefetch=True)
    result = await c.outcome('forced')
    require(result['reason'] == 'worker_timeout', 'lookahead grant incorrectly disarmed the T2W watchdog')

    for mode in ('finish_timeout', 'worker_timeout', 'aborted', 'crash'):
        await c.start(mode, finishTimeout=0.3, operationTimeout=0.5 if mode == 'worker_timeout' else 10)
        (c.run / 'hold.LLM').touch(); await c.send('next'); await c.event('stage', stage='LLM')
        started = time.monotonic()
        if mode == 'crash':
            os.kill(c.pid, signal.SIGKILL)
        elif mode == 'aborted':
            await c.send('abort')
        elif mode == 'finish_timeout':
            await c.send('finish'); await c.event('finishing')
        result = await c.outcome('failed' if mode == 'crash' else 'forced')
        require(time.monotonic() - started < 2, 'host did not bound the wait')
        require(mode == 'crash' or result['reason'] == mode, f'wrong shutdown reason: {result}')
        rows = snapshots(c.run)
        require(rows[-1]['event']['kind'] == 'StartLlm' and rows[-1]['state']['jobs']['$set'], 'invented device retirement')
        require(not any(e['event'] == 'closed' for e in c.events), 'forged clean shutdown')


async def real_cases(c):
    await c.start('real-finish')
    await c.next_to_idle(2); await c.next_to_idle(3)
    require(c.frames > 0, 'fixture did not produce speech before EOF')
    await c.send('finish'); await c.graceful(2, 1); await asyncio.to_thread(replay, c.run)
    baseline, = (e for e in c.events if e['event'] == 'decision' and e['id'] == 2)

    await c.start('real-suspend')
    await c.next_to_idle(2)
    await c.send('suspend'); await c.event('suspended', epoch=2)
    await c.send('resume'); await c.event('resumed', epoch=2)
    await c.event('awaiting_input', id=2)  # pre-suspend credit was revoked
    await c.send('next'); resumed = await c.event('decision', id=2, epoch=2)
    require((resumed['decision'], resumed['text']) == (baseline['decision'], baseline['text']),
            'pausing between real inputs changed the model decision, text or KV history')
    await c.event('awaiting_input', id=3)
    await c.send('finish'); await c.graceful(2, 1); await asyncio.to_thread(replay, c.run)

    await c.start('real-listen-probability')
    await c.next_to_idle(2)
    await c.send('update_runtime_params', listen_prob_scale=-1)
    await c.event('rejected', reason='listen_prob_scale must be a number in [0, 8]')
    await c.send('update_runtime_params', listen_prob_scale=8)
    await c.event('runtime_params', listen_prob_scale=8, epoch=1)
    await c.send('next'); await c.event('decision', id=2, epoch=1, decision='Listen')
    require(baseline['decision'] == 'Speak', 'real A/B fixture did not exercise listen bias')
    await c.event('awaiting_input', id=3)
    await c.send('finish'); await c.graceful(2, 0); await asyncio.to_thread(replay, c.run)

    await c.start('real-interrupt')
    await c.next_to_idle(2); await c.next_to_idle(3)
    await c.send('next'); await c.event('stage', stage='T2W', id=3)
    await c.send('interrupt'); ack = await c.event('interrupted'); require(ack['epoch'] == 2, 'missing cancellation')
    await c.event('awaiting_input', id=4); await c.next_to_idle(5)
    require(not any(e['event'] == 'audio' and e['id'] == 3 for e in c.events), 'old T2W escaped')
    require(any(e['event'] == 'audio' and e['epoch'] == 2 and e['id'] == 4 for e in c.events), 'no audio after interrupt')
    await c.send('finish'); await c.graceful(4, 1); await asyncio.to_thread(replay, c.run)

    await c.start('real-overlap-interrupt', worker_args=['--overlap-encode'])
    await c.next_to_idle(2); await c.next_to_idle(3)
    await c.next_to_idle(4)
    await c.send('next'); await c.event('stage', stage='Encode', id=4)
    await c.send('interrupt'); await c.event('interrupted', epoch=2)
    await c.event('audio', id=4, epoch=2)
    require(not any(e['event'] == 'audio' and e['id'] == 3 for e in c.events), 'old PCM escaped the concurrent cut')
    await c.send('finish'); await c.graceful(4, 1); await asyncio.to_thread(replay, c.run)

    # Interrupt an open turn and finish without admitting anything else. No
    # device tail from the previous epoch may be revived just because of EOF.
    await c.start('interrupt-then-finish')
    await c.next_to_idle(2); await c.next_to_idle(3)
    before = c.frames; require(before > 0, 'expected an open speaking turn')
    await c.send('interrupt'); await c.event('interrupted')
    await c.send('finish'); await c.graceful(2, 0)
    require(c.frames == before, 'cancelled speech was flushed at EOF')
    await asyncio.to_thread(replay, c.run)

    broken = c.root / 'broken.wav'; broken.write_bytes(b'invalid WAV\n')
    await c.start('quarantined', inputs=[broken]); await c.send('next')
    await c.event('error', life='Quarantined'); await c.outcome('failed')
    state = snapshots(c.run)[-1]['state']
    require(state['life'] == 'Quarantined' and len(state['jobs']['$set']) == 1, 'fault synthesized retirement')
    await asyncio.to_thread(replay, c.run)


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', type=Path, default='build/session-host/debug/omni-session-host')
    parser.add_argument('--worker', type=Path, required=True)
    parser.add_argument('--model', type=Path, help='required for the real worker, unused for --fixture')
    parser.add_argument('--upstream', type=Path, help='required for real WAV fixtures')
    parser.add_argument('--output', type=Path, required=True, help='new evidence directory')
    parser.add_argument('--fixture', action='store_true', help='use only with omni_session_fixture')
    a = parser.parse_args()
    if not a.fixture and not (a.upstream and a.model): parser.error('real run needs --upstream and --model')
    root = a.output.resolve(); root.mkdir()
    quiet = root / 'silence.wav'
    with wave.open(str(quiet), 'wb') as f:
        f.setparams((1, 2, 16000, 0, 'NONE', 'not compressed')); f.writeframes(bytes(32000))
    if a.fixture:
        model = root / 'weights/model.gguf'; inputs = [quiet, quiet]; reference = quiet
        for name in ('model.gguf', 'tts/MiniCPM-o-4_5-tts-F16.gguf', 'tts/MiniCPM-o-4_5-projector-F16.gguf',
                     'audio/MiniCPM-o-4_5-audio-F16.gguf', *('token2wav-gguf/' + f + '.gguf' for f in
                     ('encoder', 'flow_matching', 'flow_extra', 'prompt_cache', 'hifigan2'))):
            path = model.parent / name; path.parent.mkdir(parents=True, exist_ok=True); path.touch()
    else:
        model = a.model.resolve(); assets = a.upstream.resolve() / 'tools/omni/assets'
        inputs = [assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in range(2)]
        reference = assets / 'default_ref_audio/default_ref_audio.wav'
    with (root / 'worker.log').open('wb') as log:
        proc = await asyncio.create_subprocess_exec(a.host.resolve(), a.worker.resolve(), stdin=asyncio.subprocess.PIPE,
                                                    stdout=asyncio.subprocess.PIPE, stderr=log)
        try:
            c = Client(proc, root, model, reference, inputs + [quiet] * 3, a.fixture)
            await (gated_cases(c) if a.fixture else real_cases(c))
            stale = c.id
            await c.start('invalid-input', fail=True, ready=False)
            await c.event('error'); await c.outcome('failed')
            await c.start('restart')
            await c.send('abort', sid=stale); await c.event('host_error')
            await c.send('finish'); await c.graceful(0, 0); await asyncio.to_thread(replay, c.run)
        finally:
            proc.stdin.close()
            try: await asyncio.wait_for(proc.wait(), 4)
            except asyncio.TimeoutError:
                proc.kill(); await proc.wait()
            require(proc.returncode == 0, f'host exit {proc.returncode}; see {log.name}')


if __name__ == '__main__':
    try: asyncio.run(main())
    except (ValueError, RuntimeError, OSError, asyncio.TimeoutError) as error: sys.exit(f'FAIL: {error!r}')
