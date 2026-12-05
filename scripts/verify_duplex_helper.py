#!/usr/bin/env python3
"""Real resident Helper with binary PCM over stdio; no devices or WAV output."""
import argparse
import asyncio
import json
import math
from pathlib import Path
import struct
import sys
import time
import wave

from verify_native_audio import require


PREFIX = struct.Struct('<QQQI')
LIMIT = 1024 * 1024
LOAD_STAGES = ('validating', 'llm', 'tts', 'apm', 'token2wav', 'warming_up')
FOOTPRINT_EVENTS = {'bundle_ready', 'session_ready', 'unit_metrics', 'resumed', 'closed', 'bundle_unloaded', 'status',
                    'vision_state'}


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

    async def input_pcm(self, credit, pcm, generation=None, flags=0, *, image=b''):
        body = PREFIX.pack(generation if generation is not None else credit['generation'],
                           credit['next_unit_seq'], credit['epoch'], flags) + pcm + image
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
                if event['event'] in FOOTPRINT_EVENTS:
                    if sys.platform == 'darwin':
                        footprint = event.get('footprint_bytes')
                        require(type(footprint) is int and footprint > 0, f'missing macOS footprint: {event}')
                    else:
                        require('footprint_bytes' not in event, f'unexpected non-macOS footprint: {event}')
                if event['event'] == wanted:
                    return event
                require(event['event'] not in ('faulted', 'rejected', 'closed', 'bye'), f'waiting for {wanted}: {event}')

    async def status(self, *, loaded, active, generation):
        await self.send('get_status')
        status = await self.receive('status')
        require(status.get('bundle_loaded') is loaded and status.get('session_active') is active
                and type(status.get('generation')) is int and status['generation'] == generation, f'bad status: {status}')
        return status

    async def converse(self, label, inputs, *, old_generation=None, pause=False):
        start = time.monotonic()
        await self.send('create_session', session_id=label, startup_listen=1, overlap_encode=pause)
        ready = await self.receive('session_ready')
        ready_ms = 1000 * (time.monotonic() - start)
        generation = ready['generation']
        require(ready['session_id'] == label and ready['kv']['kv_used'] == ready['kv']['kv_system_preserved'], 'bad ready')
        credit = await self.receive('input_credit')
        status = await self.status(loaded=True, active=True, generation=generation)
        require(status.get('vision_loaded') is False and status.get('vision_tier') == 'audio_only'
                and status.get('vision_stride') == 0, f'default session loaded vision: {status}')
        if old_generation is not None:
            await self.input_pcm(credit, inputs[0], generation=old_generation)
            rejected = await self.receive('rejected')
            require(rejected['op'] == 'push_unit', 'old generation accepted')
        if pause:
            await self.send('suspend', generation=generation)
            suspended = await self.receive('suspended')
            require(suspended['epoch'] == credit['epoch'] + 1 and suspended['kv'] == ready['kv'], 'pause changed KV')
            await self.status(loaded=True, active=True, generation=generation)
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
            and 'vision_frame' not in e['metrics']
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
        require(all('ms_vpm' not in e['metrics'] and 'vision_frame' not in e['metrics'] for e in unit_metrics_events),
                'unexpected vision telemetry on PCM-only input')
        require(any(e['nonzero'] for e in audio) and all(e['epoch'] == credit['epoch'] for e in audio), 'no fresh audible PCM')
        summary = closed['summary_metrics']
        require(summary['total_units'] == len(inputs) and all(
            summary[f'{kind}_units'] == sum(e[1] == kind for e in decisions)
            for kind in ('speak', 'listen', 'listen_with_tail')
        ), f'bad summary counts: {summary}')
        kv_samples = [e['kv'] for e in events if 'kv' in e]
        require(summary['kv_peak_used'] >= max(kv['kv_used'] for kv in kv_samples)
                and all(summary[k] == kv_samples[-1][k] for k in ('dropped_turns', 'dropped_units')),
                f'bad KV summary: {summary}')
        require(math.isfinite(summary['first_pcm_ms']) and summary['first_pcm_ms'] > 0
                and 0 < summary['decision_p50_ms'] <= summary['decision_p95_ms'] < math.inf,
                f'bad first PCM or decision timing: {summary}')
        wall_samples = sorted(e['metrics']['ms_unit_wall'] for e in decision_events + unit_metrics_events
                              if 'ms_unit_wall' in e['metrics'])
        for pct in (50, 95):
            require(summary[f'unit_total_p{pct}_ms'] == wall_samples[math.ceil(len(wall_samples) * pct / 100) - 1],
                    f'P{pct} unit_total disagrees with per-unit samples: {summary}')
        frames = sum(e['frames'] for e in audio)
        print(f'PASS {label}: generation={generation} ready_ms={ready_ms:.1f}, {frames} PCM frames', flush=True)
        return generation, decisions, frames

    async def playback_recovery(self, inputs):
        await self.send('create_session', session_id='playback-recovery', startup_listen=1, overlap_encode=False)
        ready = await self.receive('session_ready')
        generation = ready['generation']
        rollback_fields = ('kv_revision', 'rolled_back_units', 'rolled_back_tokens')
        require(all(ready['kv'][key] == 0 for key in rollback_fields), 'dirty KV in new session')
        credit = await self.receive('input_credit')
        for seq in range(1, 5):
            await self.input_pcm(credit, inputs[seq - 1], flags=seq == 4)
            decision = await self.receive('decision')
            require(decision['unit_seq'] == seq, f'wrong decision identity: {decision}')
            if seq == 1:
                credit = await self.receive('input_credit')
                continue
            if seq == 4:
                require(decision['decision'] == 'listen_with_tail' and not decision['text'], f'expected a Listen tail: {decision}')
            else:
                require(decision['decision'] == 'speak' and decision['text'], f'expected spoken text: {decision}')
            audio = await self.receive('audio_pcm')
            require(audio['unit_seq'] == seq and audio['nonzero'], f'expected emitted PCM: {audio}')
            # The helper can send the next credit before it reads the ack.
            # Save and use that same credit after the round trip.
            credit = await self.receive('input_credit')
            if seq == 2:
                ack = dict(generation=generation, unit_seq=seq, epoch=audio['epoch'], played_frames=audio['frames'])
                for invalid in (dict(ack, played_frames=audio['frames'] + 1), dict(ack, played_frames=-1),
                                dict(ack, generation=generation - 1), dict(ack, epoch=audio['epoch'] + 1)):
                    await self.send('ack_playback', **invalid)
                    require((await self.receive('rejected'))['op'] == 'ack_playback', f'accepted invalid ack {invalid}')
                await self.send('ack_playback', **ack)
                reply = await self.receive('playback_acked')
                require(all(reply[key] == value for key, value in ack.items()), f'wrong ack echo: {reply}')
            if seq == 4:
                await self.send('ack_playback', generation=generation, unit_seq=seq, epoch=audio['epoch'], played_frames=audio['frames'])
                require((await self.receive('rejected'))['op'] == 'ack_playback', 'ack skipped an earlier delivered unit')

        # Unit 3 remains unacknowledged. Unit 4 was already processed in
        # the old context and must now be replayed, not dropped or shifted.
        await self.send('interrupt', generation=generation)
        cut = await self.receive('interrupted')
        before, after = decision['kv'], cut['kv']
        require(after['kv_revision'] == before['kv_revision'] + 1 and after['rolled_back_units'] == 1
                and after['rolled_back_tokens'] > 0 and before['kv_used'] > after['kv_used'] > after['kv_system_preserved'],
                f'bad post-rollback KV: {before} -> {after}')
        credit = await self.receive('input_credit')
        require(credit['epoch'] == cut['epoch'] and credit['next_unit_seq'] == 5, f'bad continuation: {credit}')
        await self.send('ack_playback', **ack)
        require((await self.receive('rejected'))['op'] == 'ack_playback', 'ack crossed interrupt epoch')
        await self.input_pcm(credit, inputs[4], flags=1)
        resumed = await self.receive('decision')
        require(resumed['unit_seq'] == 5 and resumed['decision'] == 'listen'
                and all(resumed['kv'][key] == after[key] for key in rollback_fields), f'bad continuation: {resumed}')
        await self.send('finish', generation=generation)
        closed = await self.receive('closed')
        require(closed['committed'] == closed['admitted'] == 5, f'input lost on replay: {closed}')
        print(f"PASS ack_playback/playback_acked: {ack['played_frames']} frames; interrupt KV "
              f"{before['kv_used']}->{after['kv_used']}, revision={after['kv_revision']}, "
              f"rolled_back_units={after['rolled_back_units']} rolled_back_tokens={after['rolled_back_tokens']}", flush=True)

    async def abort_after_listen(self, inputs):
        # The low watermarks used by the native audio verifier force a real KV
        # slide. The decision only exposes the post-slide snapshot.
        await self.send('create_session', session_id='abort-no-pcm', kv_high_water=120, kv_low_water=100)
        ready = await self.receive('session_ready')
        decisions = []
        for pcm in inputs:
            credit = await self.receive('input_credit')
            await self.input_pcm(credit, pcm, flags=1)
            decision = await self.receive('decision')
            require(decision['decision'] == 'listen', f'expected forced Listen: {decision}')
            decisions.append(decision)
        await self.send('abort', generation=ready['generation'])
        closed = await self.receive('closed')
        summary = closed['summary_metrics']
        require(closed['aborted'] and closed['admitted'] == closed['committed'] == len(inputs)
                and summary['total_units'] == summary['listen_units'] == len(inputs)
                and summary['speak_units'] == summary['listen_with_tail_units'] == 0
                and 'first_pcm_ms' not in summary
                and not any(e['event'] == 'audio_pcm' and e['generation'] == ready['generation'] for e in self.seen),
                f'bad zero-PCM abort summary: {closed}')
        require(summary['dropped_turns'] == 0 and summary['dropped_units'] == decisions[-1]['kv']['dropped_units'] > 0
                and summary['kv_peak_used'] > 120 >= max(e['kv']['kv_used'] for e in decisions), f'bad pre-slide KV peak: {summary}')
        require(decisions[-1]['kv']['kv_revision'] > 0 and decisions[-1]['kv']['rolled_back_units'] == 0,
                'sliding window failed to invalidate the KV revision independently of playback')
        walls = sorted(e['metrics']['ms_unit_wall'] for e in decisions)
        for pct in (50, 95):
            wall = walls[math.ceil(len(walls) * pct / 100) - 1]
            require(wall > 0 and summary[f'decision_p{pct}_ms'] == summary[f'unit_total_p{pct}_ms'] == wall,
                    f'bad Listen summary percentiles: {summary}')
        print(f"PASS aborted Listen: dropped_units={summary['dropped_units']} kv_peak={summary['kv_peak_used']}, "
              'measured decision/unit time retained, first_pcm_ms omitted', flush=True)
        return ready['generation']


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
            cold = await client.status(loaded=False, active=False, generation=0)
            await client.send('load_bundle', model_path=str(args.model),
                              reference_audio_path=str(assets / 'default_ref_audio/default_ref_audio.wav'))
            loaded = await client.receive('bundle_ready')
            progress = [e for e in client.seen if e['event'] == 'bundle_loading']
            require(tuple(e['stage'] for e in progress) == LOAD_STAGES and all(
                type(e.get('progress')) in (int, float) and math.isclose(e['progress'], i / len(LOAD_STAGES), abs_tol=1e-6)
                for i, e in enumerate(progress)
            ), f'bad bundle loading progress: {progress}')
            print(f'PASS bundle_loading: {" -> ".join(LOAD_STAGES)}', flush=True)
            loaded_status = await client.status(loaded=True, active=False, generation=0)
            require(loaded_status.get('vision_loaded') is False, 'default bundle loaded vision')
            if sys.platform == 'darwin':
                require(loaded_status['footprint_bytes'] > cold['footprint_bytes'], 'model load did not change status footprint')
            inputs = fixtures(assets)
            await client.send('create_session', session_id='bad-tuning', llm_temperature=-1.0)
            bad = await client.receive('rejected')
            require(bad['op'] == 'create_session', f'expected rejected create_session: {bad}')
            generation, decisions, frames = await client.converse('first', inputs, pause=True)
            next_gen, next_decisions, next_frames = await client.converse('second', inputs, old_generation=generation)
            require(next_gen > generation and decisions == next_decisions and frames == next_frames, 'bundle reuse changed output')
            await client.status(loaded=True, active=False, generation=next_gen)
            await client.playback_recovery(inputs)
            last_gen = await client.abort_after_listen(inputs)
            require(sum(e['event'] == 'bundle_loading' for e in client.seen) == len(LOAD_STAGES), 'reloaded bundle')
            await client.send('unload_bundle')
            unloaded = await client.receive('bundle_unloaded')
            await client.status(loaded=False, active=False, generation=last_gen)
            if sys.platform == 'darwin':
                print(f"PASS status and dynamic phys_footprint: cold={cold['footprint_bytes']} "
                      f"loaded={loaded['footprint_bytes']} unloaded={unloaded['footprint_bytes']} bytes", flush=True)
            else:
                print('PASS status: footprint omitted on non-macOS', flush=True)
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
