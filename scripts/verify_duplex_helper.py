#!/usr/bin/env python3
"""Real resident Helper with binary PCM over stdio; no devices or WAV output."""
import argparse
import asyncio
import json
from pathlib import Path
import struct
import sys
import time
import wave

from verify_native_audio import require


PREFIX = struct.Struct('<QQQI')
LIMIT = 1024 * 1024


def packet(kind, data):
    return struct.pack('<IB', len(data) + 1, kind) + data


class Helper:
    def __init__(self, proc, evidence):
        self.proc, self.evidence = proc, evidence
        self.seen = []

    async def send(self, op, **params):
        body = json.dumps(dict(v=1, op=op, **params)).encode()
        self.proc.stdin.write(packet(1, body))
        await self.proc.stdin.drain()

    async def input_pcm(self, credit, pcm, generation=None):
        body = PREFIX.pack(generation if generation is not None else credit['generation'],
                           credit['next_unit_seq'], credit['epoch'], 0) + pcm
        frame = packet(2, body)
        # Exercise partial header/payload transport, not a read=frame assumption.
        for piece in (frame[:2], frame[2:3001], frame[3001:]):
            self.proc.stdin.write(piece)
            await self.proc.stdin.drain()

    async def receive(self, wanted):
        async with asyncio.timeout(40):
            while True:
                length, = struct.unpack('<I', await self.proc.stdout.readexactly(4))
                require(0 < length <= LIMIT, f'invalid output length {length}')
                frame = await self.proc.stdout.readexactly(length)
                if frame[0] == 1:
                    event = json.loads(frame[1:])
                    require(event['v'] == 1, 'wrong protocol version')
                else:
                    require(frame[0] == 3 and len(frame) > 1 + PREFIX.size, 'invalid output frame kind/size')
                    generation, seq, epoch, final = PREFIX.unpack_from(frame, 1)
                    pcm = frame[1 + PREFIX.size:]
                    require(len(pcm) % 2 == 0 and final in (0, 1), 'invalid PCM metadata')
                    event = dict(event='audio_pcm', generation=generation, unit_seq=seq, epoch=epoch,
                                 frames=len(pcm) // 2, nonzero=any(pcm), final=bool(final))
                self.seen.append(event)
                self.evidence.write(json.dumps(event, ensure_ascii=False) + '\n')
                if event['event'] == wanted:
                    return event
                require(event['event'] not in ('faulted', 'rejected', 'closed', 'bye'), f'waiting for {wanted}: {event}')

    async def converse(self, label, inputs, *, old_generation=None, pause=False):
        start = time.monotonic()
        await self.send('create_session', session_id=label, startup_listen=1, overlap_encode=pause)
        ready = await self.receive('session_ready')
        ready_ms = 1000 * (time.monotonic() - start)
        generation = ready['generation']
        require(ready['session_id'] == label and ready['kv']['kv_used'] == ready['kv']['kv_system_preserved'], 'bad ready')
        credit = await self.receive('input_credit')
        if old_generation is not None:
            await self.input_pcm(credit, inputs[0], generation=old_generation)
            rejected = await self.receive('rejected')
            require(rejected['op'] == 'push_unit', 'old generation accepted')
        if pause:
            await self.send('suspend', generation=generation)
            suspended = await self.receive('suspended')
            require(suspended['epoch'] == credit['epoch'] + 1 and suspended['kv'] == ready['kv'], 'pause changed KV')
            await self.input_pcm(credit, inputs[0])
            require((await self.receive('rejected'))['op'] == 'push_unit', 'stale credit accepted')
            await self.send('resume', generation=generation)
            require((await self.receive('resumed'))['epoch'] == suspended['epoch'], 'bad resumed epoch')
            credit = await self.receive('input_credit')
        for seq, pcm in enumerate(inputs, 1):
            require(credit['generation'] == generation and credit['next_unit_seq'] == seq, 'input credit out of order')
            await self.input_pcm(credit, pcm)
            credit = await self.receive('input_credit')
        await self.send('finish', generation=generation)
        closed = await self.receive('closed')
        require(closed['admitted'] == closed['committed'] == len(inputs) and not closed['aborted'], 'session did not drain')
        events = [e for e in self.seen if e.get('generation') == generation]
        decisions = [(e['unit_seq'], e['decision'], e['text']) for e in events if e['event'] == 'decision']
        decision_events = [e for e in events if e['event'] == 'decision']
        unit_metrics_events = [e for e in events if e['event'] == 'unit_metrics']
        audio = [e for e in events if e['event'] == 'audio_pcm']
        require([e[0] for e in decisions] == list(range(1, len(inputs) + 1)), 'decision sequence mismatch')
        require(all(
            isinstance(e.get('metrics'), dict)
            and e['metrics'].get('ms_apm', 0) > 0
            and e['metrics'].get('ms_llm_prefill', 0) > 0
            and e['metrics'].get('ms_llm_decode', 0) > 0
            and 'ms_vpm' not in e['metrics']
            and 'ms_tts' not in e['metrics']
            for e in decision_events
        ), 'invalid decision metrics payload')
        require(any(
            isinstance(e.get('metrics'), dict)
            and e['metrics'].get('ms_tts', 0) > 0
            and e['metrics'].get('ms_t2w_mel', 0) > 0
            and e['metrics'].get('ms_t2w_vocoder', 0) > 0
            and e['metrics'].get('ms_unit_wall', 0) > 0
            and e['metrics'].get('rtf', 0) > 0
            for e in unit_metrics_events
        ), 'missing speaking unit_metrics payload')
        require(any(e['nonzero'] for e in audio) and all(e['epoch'] == credit['epoch'] for e in audio), 'no fresh audible PCM')
        frames = sum(e['frames'] for e in audio)
        print(f'PASS {label}: generation={generation} ready_ms={ready_ms:.1f}, {frames} PCM frames', flush=True)
        return generation, decisions, frames


def fixtures(assets):
    speech = [assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in range(2)]
    units = []
    for path in speech:
        with wave.open(str(path), 'rb') as audio:
            require((audio.getnchannels(), audio.getsampwidth(), audio.getframerate(), audio.getnframes())
                    == (1, 2, 16000, 16000), f'unexpected fixture format: {path}')
            units.append(audio.readframes(16000))
    return units + [bytes(32000)] * 3


async def run(args):
    root = args.output
    root.mkdir()
    work = root / 'no-record'
    work.mkdir()
    assets = args.upstream / 'tools/omni/assets'
    with (root / 'helper.log').open('wb') as log, (root / 'events.ndjson').open('w') as evidence:
        proc = await asyncio.create_subprocess_exec(args.helper, '--stdio', cwd=work, stderr=log,
                stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        client = Helper(proc, evidence)
        try:
            hello = await client.receive('hello')
            require((hello['capture_rate'], hello['playback_rate']) == (16000, 24000), 'wrong PCM formats')
            await client.send('load_bundle', model_path=str(args.model),
                              reference_audio_path=str(assets / 'default_ref_audio/default_ref_audio.wav'))
            loaded = await client.receive('bundle_ready')
            require(loaded['footprint_bytes'] > 0, 'missing Helper footprint')
            inputs = fixtures(assets)
            await client.send('create_session', session_id='bad-tuning', llm_temperature=-1.0)
            bad = await client.receive('rejected')
            require(bad['op'] == 'create_session', f'expected rejected create_session: {bad}')
            generation, decisions, frames = await client.converse('first', inputs, pause=True)
            next_gen, next_decisions, next_frames = await client.converse('second', inputs, old_generation=generation)
            require(next_gen > generation and decisions == next_decisions and frames == next_frames, 'bundle reuse changed output')
            require(sum(e['event'] == 'bundle_loading' for e in client.seen) == 1, 'reloaded bundle')
            await client.send('shutdown')
            await client.receive('bye')
            require(await asyncio.wait_for(proc.wait(), 5) == 0, 'Helper did not exit after shutdown')
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()
    require(not list(work.iterdir()), 'Helper left files in working directory')
    print('PASS resident Helper: binary PCM, matching results, stale generation rejected, zero recording files', flush=True)
    if args.swift_host:
        pcm_units = []
        for i, pcm in enumerate(inputs):
            path = root / f'unit-{i}.pcm'
            path.write_bytes(pcm)
            pcm_units.append(path)
        with (root / 'swift-host.log').open('wb') as log:
            swift = await asyncio.create_subprocess_exec(args.swift_host, args.helper, args.model,
                    assets / 'default_ref_audio/default_ref_audio.wav', *pcm_units,
                    cwd=work, stdout=asyncio.subprocess.PIPE, stderr=log)
            try:
                stdout, _ = await asyncio.wait_for(swift.communicate(), 90)
                require(swift.returncode == 0, 'Swift host check failed; see swift-host.log')
                print(stdout.decode(), end='')
            finally:
                if swift.returncode is None:
                    swift.kill()
                    await swift.wait()
        require(not list(work.iterdir()), 'Swift host check left files in working directory')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('helper', 'upstream', 'model', 'output'):
        parser.add_argument('--' + key, required=True, type=lambda s: Path(s).resolve())
    parser.add_argument('--swift-host', type=lambda s: Path(s).resolve(), help='also run omni-helper-check with watchdog fault injection')
    try:
        asyncio.run(run(parser.parse_args()))
    except (OSError, ValueError, RuntimeError, TimeoutError, asyncio.IncompleteReadError) as error:
        sys.exit(f'FAIL: {error!r}')
