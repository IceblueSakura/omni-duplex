#!/usr/bin/env python3
"""Measure real MiniCPM-o vision tiers on macOS/Metal through the v1 Helper."""
import argparse
import asyncio
import json
import math
from pathlib import Path
import statistics
import sys
import time
import wave

from verify_duplex_helper import Helper, require


MIB = 1024 ** 2
METRICS = ('ms_apm', 'ms_vpm', 'ms_llm_prefill', 'ms_llm_decode', 'ms_tts', 'ms_t2w_mel',
           'ms_t2w_vocoder', 'ms_unit_wall', 'rtf')


def fixtures(assets):
    folder = assets / 'test_case/duplex_omni_test_case'
    pairs = []
    for i in range(9):
        stem = folder / f'duplex_omni_test_case_{i:04}'
        with wave.open(str(stem.with_suffix('.wav')), 'rb') as audio:
            require(audio.getparams()[:4] == (1, 2, 16000, 16000), f'unexpected PCM format: {stem}')
            pcm = audio.readframes(16000)
        image = stem.with_suffix('.jpg').read_bytes()
        require(0 < len(image) <= 4 * MIB, f'invalid image size: {stem}')
        pairs.append((pcm, image))
    return pairs


def state(event, loaded, tier=None, stride=None):
    keys = ('vision_tier', 'vision_stride') if event['event'] == 'status' else ('tier', 'stride')
    require(event.get('vision_loaded') is loaded and (event.get(keys[0]), event.get(keys[1])) == (tier, stride),
            f'unexpected vision state: {event}')


def transition(label, before, after, loading):
    ms = after.get('ms_transition', 0)
    delta = (after['footprint_bytes'] - before['footprint_bytes']) / MIB
    require(math.isfinite(ms) and ms > 0 and (delta if loading else -delta) > 64,
            f'{label}: expected real transition and >64 MiB footprint change, got {ms} ms, {delta} MiB')
    print(f'PASS {label}: {ms:.3f} ms, {delta:+.3f} MiB '
          f"({before['footprint_bytes'] / MIB:.3f} -> {after['footprint_bytes'] / MIB:.3f} MiB)", flush=True)
    return dict(ms_transition=ms, delta_mib=delta, before=before, after=after)


def check_metrics(events, seq, vision):
    samples = [e for e in events if e.get('unit_seq') == seq and e['event'] in ('decision', 'unit_metrics')]
    require(samples and samples[0]['event'] == 'decision', f'missing decision/metrics for unit {seq}')
    for event in samples:
        metrics = event['metrics']
        require((metrics.get('ms_vpm', 0) > 0 if vision else 'ms_vpm' not in metrics),
                f'untruthful VPM metric for {seq}: {event}')
    metrics = samples[-1]['metrics']
    require(all(math.isfinite(metrics.get(k, 0)) and metrics.get(k, 0) > 0
                for k in ('ms_apm', 'ms_llm_prefill', 'ms_llm_decode', 'ms_unit_wall', 'rtf')), f'incomplete unit {seq}')
    return metrics, samples[0]


def summarize(label, rows):
    summary = {}
    for key in METRICS:
        values = [row[key] for row in rows if key in row]
        summary[key] = dict(n=len(values), median=statistics.median(values), min=min(values), max=max(values)) if values else None
    print(f'{label} ({len(rows)} units), median [min..max], n:', flush=True)
    for key, result in summary.items():
        print(f"  {key:16} {result['median']:8.3f} [{result['min']:.3f}..{result['max']:.3f}], {result['n']}"
              if result else f'  {key:16} omitted', flush=True)
    return summary


async def start(client, label, *, overlap, tier):
    # Use identical tuning for all trials. The paired clip starts with four
    # Listen units; the later units exercise speech and playback rollback.
    await client.send('create_session', session_id=label, startup_listen=0, overlap_encode=overlap, vision_tier=tier,
                      listen_prob_scale=0, llm_temperature=0, tts_temperature=0,
                      system_prompt='Streaming Duplex Conversation! Describe what you see in the camera in English. '
                                    'Speak immediately, even before the user finishes asking.')
    ready = await client.receive('session_ready')
    require(ready['session_id'] == label and ready['kv']['kv_revision'] == 0, f'bad session start: {ready}')
    return ready['generation'], await client.receive('input_credit')


async def finish(client, generation, units):
    await client.send('finish', generation=generation)
    event = await client.receive('closed')
    require(event['generation'] == generation and event['admitted'] == event['committed'] == units and not event['aborted'],
            f'input did not drain: {event}')


async def ladder(client, pairs):
    generation, credit = await start(client, 'paced-ladder', overlap=False, tier='audio_only')
    audio = await client.status(loaded=True, active=True, generation=generation)
    state(audio, False, 'audio_only', 0)
    await client.send('set_vision_tier', generation=generation, tier='full')
    full = await client.receive('vision_state')
    state(full, True, 'full', 1)
    loaded = transition('live VPM load', audio, full, True)
    groups = {tier: [] for tier in ('full', 'throttled', 'audio_only')}
    next_at = time.monotonic()
    pushed_at = []

    async def push(seq, pair):
        nonlocal next_at
        require(credit['next_unit_seq'] == seq and credit['generation'] == generation, f'wrong input credit: {credit}')
        await asyncio.sleep(max(0, next_at - time.monotonic()))
        pushed_at.append(time.monotonic())
        next_at = pushed_at[-1] + 1.0  # no catch-up burst if a unit ran late
        await client.input_pcm(credit, pair[0], image=pair[1])

    for seq in range(1, 4):
        await push(seq, pairs[seq - 1])
        credit = await client.receive('input_credit')
        row, decision = check_metrics(client.seen, seq, True)
        groups['full'].append(row)

    await client.send('set_vision_tier', generation=generation, tier='throttled', stride=3)
    throttled = await client.receive('vision_state')
    state(throttled, True, 'throttled', 3)
    require('ms_transition' not in throttled, 'tier-only change reported a physical transition')

    for seq in range(4, 8):
        await push(seq, pairs[seq - 1])
        if seq == 7:
            stage = await client.receive('stage')
            require(stage['stage'] == 'encode' and stage['unit_seq'] == seq, f'expected in-flight Encode: {stage}')
            await client.send('set_vision_tier', generation=generation, tier='audio_only')
            pending = await client.receive('vision_state')
            state(pending, True, 'throttled', 3)
            require(pending.get('pending') is True and 'ms_transition' not in pending, f'untruthful pending state: {pending}')
            unloaded = await client.receive('vision_state')
            state(unloaded, False, 'audio_only', 0)
            require(not unloaded.get('pending') and unloaded['generation'] == generation
                    and unloaded['session_id'] == 'paced-ladder', f'wrong completion: {unloaded}')
            reclaimed = transition('live VPM unload at Encode retirement', pending, unloaded, False)
        credit = await client.receive('input_credit')
        row, decision = check_metrics(client.seen, seq, seq in (4, 7))
        groups['throttled'].append(row)

    # Reclaim during the response so we can see audio continue without VPM.
    # Finish the clip with JPEGs that must be ignored, then send just PCM.
    checkpoint = decision['kv']
    epoch = decision['epoch']
    status = await client.status(loaded=True, active=True, generation=generation)
    state(status, False, 'audio_only', 0)
    first_audio_seq = 8
    remaining = [*pairs[7:], (pairs[-1][0], b'')]
    for seq, pair in enumerate(remaining, first_audio_seq):
        await push(seq, pair)
        credit = await client.receive('input_credit')
        row, decision = check_metrics(client.seen, seq, False)
        groups['audio_only'].append(row)
        kv = decision['kv']
        require(decision['generation'] == generation and decision['epoch'] == epoch
                and kv['kv_revision'] == checkpoint['kv_revision'] and kv['kv_used'] > checkpoint['kv_used']
                and kv['kv_system_preserved'] == checkpoint['kv_system_preserved'], f'KV lost after unload: {decision}')
    spoken_frames = sum(e['frames'] for e in client.seen if e['event'] == 'audio_pcm' and e['generation'] == generation
                        and e['unit_seq'] >= first_audio_seq and e['nonzero'])
    require(spoken_frames, 'no audible audio-only reply after live VPM unload')
    print(f"PASS same-session audio after unload: generation={generation}, epoch={epoch}, "
          f"KV used {checkpoint['kv_used']} -> {kv['kv_used']}, revision={kv['kv_revision']}, "
          f"{spoken_frames} audible PCM frames", flush=True)
    await client.send('suspend', generation=generation)
    suspended = await client.receive('suspended')
    require(suspended['kv'] == kv, 'suspend disturbed post-unload KV')
    await client.send('resume', generation=generation)
    resumed = await client.receive('resumed')
    require(resumed['kv'] == kv, 'resume disturbed post-unload KV')
    await client.receive('input_credit')
    await finish(client, generation, first_audio_seq - 1 + len(remaining))
    intervals = [1000 * (b - a) for a, b in zip(pushed_at, pushed_at[1:])]
    print(f'Paced ladder push intervals: {min(intervals):.3f}..{max(intervals):.3f} ms, target 1000 ms', flush=True)
    return dict(load=loaded, unload=reclaimed, audio_kv=kv, audio_reply_frames=spoken_frames, push_intervals_ms=intervals,
                metrics={tier: summarize(f'paced {tier}', rows) for tier, rows in groups.items()})


async def full_trial(client, pairs, overlap):
    label = f'full-overlap-{int(overlap)}'
    begin = len(client.seen)
    generation, credit = await start(client, label, overlap=overlap, tier='full')
    start_at = time.monotonic()
    for seq, (pcm, image) in enumerate(pairs, 1):
        require(credit['next_unit_seq'] == seq, f'wrong credit for {label}: {credit}')
        await client.input_pcm(credit, pcm, image=image)
        credit = await client.receive('input_credit')
    if credit['prefetch']:
        await client.receive('input_idle')
    wall_ms = 1000 * (time.monotonic() - start_at)
    events = client.seen[begin:]
    rows = [check_metrics(events, seq, True)[0] for seq in range(1, len(pairs) + 1)]
    metrics_at = {e['unit_seq']: i for i, e in enumerate(events) if e['event'] == 'unit_metrics'}
    prefetch = {e['next_unit_seq'] for e in events if e['event'] == 'input_credit' and e['prefetch']}
    # A credit alone is not proof of overlap. Encode must dispatch before the
    # previous speech job retires (native admission also gates on vocoder_started).
    overlapped = [e['unit_seq'] for i, e in enumerate(events) if e['event'] == 'stage' and e['stage'] == 'encode'
                  and e['unit_seq'] <= len(pairs) and e['unit_seq'] in prefetch
                  and i < metrics_at.get(e['unit_seq'] - 1, -1)]
    require(bool(overlapped) == overlap, f'{label}: wrong Encode overlap, prefetch={prefetch}, overlap={overlapped}')
    decisions = [(e['unit_seq'], e['decision'], e['text']) for e in events if e['event'] == 'decision']
    audio = [e for e in events if e['event'] == 'audio_pcm']
    pcm_frames = [(e['unit_seq'], e['frames']) for e in audio]
    require(any(e['nonzero'] for e in audio) and any(all(k in row for k in ('ms_tts', 'ms_t2w_mel', 'ms_t2w_vocoder')) for row in rows),
            f'{label}: did not exercise the speaking pipeline')

    # Leave playback unacknowledged. A true rewind truncates and replays the
    # affected suffix, whose retained inputs all include image embeddings.
    before = check_metrics(events, len(pairs), True)[1]['kv']
    await client.send('interrupt', generation=generation)
    cut = await client.receive('interrupted')
    after = cut['kv']
    require(after['kv_revision'] == before['kv_revision'] + 1
            and after['rolled_back_units'] > 0 and after['rolled_back_tokens'] > 0
            and after['kv_system_preserved'] < after['kv_used'] < before['kv_used'],
            f'expected real vision KV replay: {before} -> {after}')
    credit = await client.receive('input_credit')
    require(credit['epoch'] == cut['epoch'] and credit['next_unit_seq'] == len(pairs) + 1, 'stale credit after vision rewind')
    await client.input_pcm(credit, pairs[-1][0], flags=1)  # full tier, but no image
    await client.receive('input_credit')
    _, next_decision = check_metrics(client.seen[begin:], len(pairs) + 1, False)
    require(next_decision['kv']['kv_revision'] == after['kv_revision'] and next_decision['kv']['kv_used'] > after['kv_used'],
            f'vision replay did not preserve KV: {next_decision}')
    await finish(client, generation, len(pairs) + 1)
    print(f'PASS {label}: {wall_ms:.3f} ms for {len(pairs)} paired units, overlapping image-bearing Encode units={overlapped}', flush=True)
    print(f"  vision KV replay: used {before['kv_used']} -> {after['kv_used']}, revision {before['kv_revision']} -> "
          f"{after['kv_revision']}, rolled_back_units={after['rolled_back_units']}, "
          f"tokens={after['rolled_back_tokens']}; no ms_vpm without image", flush=True)
    return dict(overlapped_image_units=overlapped, wall_ms=wall_ms, metrics=summarize(label, rows),
                replay_before=before, replay_after=after, decisions=decisions, pcm_frames=pcm_frames)


async def run(args):
    require(sys.platform == 'darwin', 'macOS phys_footprint and Metal are required')
    assets = args.upstream / 'tools/omni/assets'
    pairs = fixtures(assets)
    root = args.output
    root.mkdir()
    work = root / 'no-record'
    work.mkdir()
    with (root / 'helper.log').open('wb') as log, (root / 'events.ndjson').open('w') as evidence:
        proc = await asyncio.create_subprocess_exec(args.helper, '--stdio', cwd=work, stderr=log,
                                                    stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        client = Helper(proc, evidence)
        try:
            await client.receive('hello')
            await client.send('load_bundle', model_path=str(args.model),
                              reference_audio_path=str(assets / 'default_ref_audio/default_ref_audio.wav'))
            cold = await client.receive('bundle_ready')
            state(await client.status(loaded=True, active=False, generation=0), False)
            print(f"Cold audio bundle: {cold['footprint_bytes']} bytes ({cold['footprint_bytes'] / MIB:.3f} MiB)", flush=True)
            await client.send('set_vision', enabled=True)
            loaded = await client.receive('vision_state')
            state(loaded, True)
            idle_load = transition('idle VPM load', cold, loaded, True)
            await client.send('set_vision', enabled=False)
            unloaded = await client.receive('vision_state')
            state(unloaded, False)
            idle_unload = transition('idle VPM unload', loaded, unloaded, False)
            await client.send('set_vision', enabled=False)
            noop = await client.receive('vision_state')
            state(noop, False)
            require('ms_transition' not in noop, 'no-op reported a transition')
            tiers = await ladder(client, pairs)
            serial = await full_trial(client, pairs, False)
            # Both full trials start with a freshly allocated VPM graph.
            await client.send('set_vision', enabled=False)
            state(await client.receive('vision_state'), False)
            overlap = await full_trial(client, pairs, True)
            require(serial['decisions'] == overlap['decisions'] and serial['pcm_frames'] == overlap['pcm_frames'],
                    'overlap changed decision/text or PCM packet lengths')
            await client.send('shutdown')
            await client.receive('bye')
            require(await asyncio.wait_for(proc.wait(), 5) == 0, 'Helper did not exit after shutdown')
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()
    require(not list(work.iterdir()), 'Helper left files in working directory')
    summary = dict(idle_load=idle_load, idle_unload=idle_unload, ladder=tiers, full_serial=serial, full_overlap=overlap)
    (root / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(f'PASS vision feasibility: {root / "summary.json"}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('helper', 'upstream', 'model', 'output'):
        parser.add_argument('--' + key, required=True, type=lambda s: Path(s).resolve())
    try:
        asyncio.run(run(parser.parse_args()))
    except (OSError, ValueError, RuntimeError, TimeoutError, asyncio.IncompleteReadError) as error:
        sys.exit(f'FAIL: {error!r}')
