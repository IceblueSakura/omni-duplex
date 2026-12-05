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


def detail(event, loaded, tier, stride, *, pressure, reason):
    state(event, loaded, tier, stride)
    require(event.get('tier') == event.get('effective_tier') == tier and event.get('stride') == stride
            and event.get('requested_tier') == 'full' and event.get('requested_stride') == 1
            and event.get('pressure') == pressure and event.get('reason') == reason, f'wrong vision detail: {event}')


def transition(label, before, after, loading, min_mib=64):
    ms = after.get('ms_transition', 0)
    delta = (after['footprint_bytes'] - before['footprint_bytes']) / MIB
    require(math.isfinite(ms) and ms > 0 and (delta if loading else -delta) > min_mib,
            f'{label}: expected real transition and >{min_mib} MiB footprint change, got {ms} ms, {delta} MiB')
    print(f'PASS {label}: {ms:.3f} ms, {delta:+.3f} MiB '
          f"({before['footprint_bytes'] / MIB:.3f} -> {after['footprint_bytes'] / MIB:.3f} MiB)", flush=True)
    return dict(ms_transition=ms, delta_mib=delta, before=before, after=after)


def check_metrics(events, seq, frame_status):
    samples = [e for e in events if e.get('unit_seq') == seq and e['event'] in ('decision', 'unit_metrics')]
    require(samples and samples[0]['event'] == 'decision', f'missing decision/metrics for unit {seq}')
    for event in samples:
        metrics = event['metrics']
        require((metrics.get('ms_vpm', 0) > 0 if frame_status == 'encoded' else 'ms_vpm' not in metrics),
                f'untruthful VPM metric for {seq}: {event}')
        require((metrics.get('vision_frame') == frame_status if frame_status else 'vision_frame' not in metrics),
                f'untruthful vision frame status for {seq}: {event}')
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
        row, decision = check_metrics(client.seen, seq, 'encoded')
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
        row, decision = check_metrics(client.seen, seq, 'encoded' if seq in (4, 7) else 'skipped_throttled')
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
        row, decision = check_metrics(client.seen, seq, 'skipped_audio_only' if pair[1] else None)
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


def adaptive_frames(events):
    frames = {}
    tier = 'full'
    ordinal = 0
    speaking = False
    transitions = []
    for e in events:
        kind = e['event']
        if kind == 'decision':
            speaking = e['decision'] != 'listen'
        elif kind == 'vision_state':
            if e['reason'] == 'speak_throttle':
                require(speaking and tier == 'full', f'throttled without a speaking decision: {e}')
                detail(e, True, 'throttled', 3, pressure='nominal', reason='speak_throttle')
            elif e['reason'] == 'speak_restore':
                require(not speaking and tier == 'throttled', f'restored without a Listen decision: {e}')
                detail(e, True, 'full', 1, pressure='nominal', reason='speak_restore')
            else:
                raise RuntimeError(f'unexpected policy transition: {e}')
            require('ms_transition' not in e, f'speaking policy should not change VPM residency: {e}')
            tier, ordinal = e['tier'], 0
            transitions.append(e)
        elif kind == 'stage' and e['stage'] == 'encode':
            require(tier == ('throttled' if speaking else 'full'), f'dispatch did not follow previous decision: {e}')
            frames[e['unit_seq']] = 'encoded' if tier == 'full' or ordinal % 3 == 0 else 'skipped_throttled'
            ordinal += 1
    require(transitions and 'skipped_throttled' in frames.values(), 'adaptive trial did not exercise speak throttling')
    return frames, transitions


async def full_trial(client, pairs, overlap, *, adaptive=False):
    label = 'adaptive-overlap' if adaptive else f'full-overlap-{int(overlap)}'
    begin = len(client.seen)
    generation, credit = await start(client, label, overlap=overlap, tier='full')
    if adaptive:
        await client.send('set_vision_policy', generation=generation, auto_throttle_while_speaking=True, throttled_stride=3)
        detail(await client.receive('vision_state'), True, 'full', 1, pressure='nominal', reason='user')
        begin = len(client.seen)
    start_at = time.monotonic()
    for seq, (pcm, image) in enumerate(pairs, 1):
        require(credit['next_unit_seq'] == seq, f'wrong credit for {label}: {credit}')
        await client.input_pcm(credit, pcm, image=image)
        credit = await client.receive('input_credit')
    if credit['prefetch']:
        await client.receive('input_idle')
    wall_ms = 1000 * (time.monotonic() - start_at)
    events = client.seen[begin:]
    frames, transitions = adaptive_frames(events) if adaptive else ({seq: 'encoded' for seq in range(1, len(pairs) + 1)}, [])
    rows = [check_metrics(events, seq, frames[seq])[0] for seq in range(1, len(pairs) + 1)]
    metrics_at = {e['unit_seq']: i for i, e in enumerate(events) if e['event'] == 'unit_metrics'}
    prefetch = {e['next_unit_seq'] for e in events if e['event'] == 'input_credit' and e['prefetch']}
    # A credit alone is not proof of overlap. Encode must dispatch before the
    # previous speech job retires (native admission also gates on vocoder_started).
    overlapped = [e['unit_seq'] for i, e in enumerate(events) if e['event'] == 'stage' and e['stage'] == 'encode'
                  and e['unit_seq'] <= len(pairs) and e['unit_seq'] in prefetch
                  and i < metrics_at.get(e['unit_seq'] - 1, -1)]
    require(bool(overlapped) == overlap, f'{label}: wrong Encode overlap, prefetch={prefetch}, overlap={overlapped}')
    decisions = [(e['unit_seq'], e['decision'], e['text']) for e in events if e['event'] == 'decision']
    speaking = [rows[seq - 1]['ms_unit_wall'] for seq, decision, _ in decisions if decision != 'listen']
    first_speech = next((seq for seq, decision, _ in decisions if decision != 'listen'), len(pairs) + 1)
    startup_listen = [seq for seq, decision, _ in decisions if seq < first_speech and decision == 'listen']
    audio = [e for e in events if e['event'] == 'audio_pcm']
    pcm_frames = [(e['unit_seq'], e['frames']) for e in audio]
    require(speaking and any(e['nonzero'] for e in audio)
            and any(all(k in row for k in ('ms_tts', 'ms_t2w_mel', 'ms_t2w_vocoder')) for row in rows),
            f'{label}: did not exercise the speaking pipeline')

    # Leave playback unacknowledged. A true rewind truncates and replays the
    # affected suffix, whose retained inputs all include image embeddings.
    before = check_metrics(events, len(pairs), frames[len(pairs)])[1]['kv']
    await client.send('interrupt', generation=generation)
    cut = await client.receive('interrupted')
    after = cut['kv']
    require(after['kv_revision'] == before['kv_revision'] + 1
            and after['rolled_back_units'] > 0 and after['rolled_back_tokens'] > 0
            and after['kv_system_preserved'] < after['kv_used'] < before['kv_used'],
            f'expected real vision KV replay: {before} -> {after}')
    credit = await client.receive('input_credit')
    require(credit['epoch'] == cut['epoch'] and credit['next_unit_seq'] == len(pairs) + 1, 'stale credit after vision rewind')
    if adaptive:
        restored = [e for e in client.seen[begin + len(events):] if e['event'] == 'vision_state']
        restore_trigger = 'Listen' if transitions[-1]['reason'] == 'speak_restore' else 'interrupt'
        if restore_trigger == 'interrupt':
            require(restored, 'interrupt did not restore full vision')
            detail(restored[-1], True, 'full', 1, pressure='nominal', reason='speak_restore')
        transitions.extend(restored)
        require(startup_listen and all(frames[seq] == 'encoded' for seq in startup_listen), 'startup Listen did not encode every frame')
        print(f'PASS adaptive admission: Listen encoded={startup_listen}, '
              f'skipped_throttled={[seq for seq, frame in frames.items() if frame == "skipped_throttled"]}; '
              f'{restore_trigger} restored full vision', flush=True)
    await client.input_pcm(credit, pairs[-1][0], flags=1)  # full tier, but no image
    await client.receive('input_credit')
    _, next_decision = check_metrics(client.seen[begin:], len(pairs) + 1, None)
    require(next_decision['kv']['kv_revision'] == after['kv_revision'] and next_decision['kv']['kv_used'] > after['kv_used'],
            f'vision replay did not preserve KV: {next_decision}')
    await finish(client, generation, len(pairs) + 1)
    print(f'PASS {label}: {wall_ms:.3f} ms for {len(pairs)} paired units, overlapping Encode units={overlapped}', flush=True)
    print(f"  vision KV replay: used {before['kv_used']} -> {after['kv_used']}, revision {before['kv_revision']} -> "
          f"{after['kv_revision']}, rolled_back_units={after['rolled_back_units']}, "
          f"tokens={after['rolled_back_tokens']}; no ms_vpm without image", flush=True)
    return dict(overlapped_encode_units=overlapped, overlapped_image_units=[seq for seq in overlapped if frames[seq] == 'encoded'],
                wall_ms=wall_ms, metrics=summarize(label, rows),
                speaking_ms=dict(n=len(speaking), median=statistics.median(speaking), max=max(speaking)),
                vision_frames=frames, policy_transitions=transitions,
                replay_before=before, replay_after=after, decisions=decisions, pcm_frames=pcm_frames)


async def idle_policy(client, pairs):
    generation, credit = await start(client, 'idle-policy', overlap=False, tier='full')
    await client.send('set_vision_policy', generation=generation, idle_unload_units=2)
    detail(await client.receive('vision_state'), True, 'full', 1, pressure='nominal', reason='user')
    begin = len(client.seen)
    await client.input_pcm(credit, pairs[0][0], flags=1, image=pairs[0][1])
    credit = await client.receive('input_credit')
    check_metrics(client.seen[begin:], 1, 'encoded')
    await client.input_pcm(credit, pairs[1][0], flags=1)
    credit = await client.receive('input_credit')
    check_metrics(client.seen[begin:], 2, None)
    warm = await client.status(loaded=True, active=True, generation=generation)
    detail(warm, True, 'full', 1, pressure='nominal', reason='user')

    await client.input_pcm(credit, pairs[2][0], flags=1)
    cold = await client.receive('vision_state')
    detail(cold, False, 'audio_only', 0, pressure='nominal', reason='idle_unload')
    unload = transition('policy idle_unload after two audio units', warm, cold, False, min_mib=768)
    credit = await client.receive('input_credit')
    check_metrics(client.seen[begin:], 3, None)

    await client.input_pcm(credit, pairs[3][0], flags=1, image=pairs[3][1])
    reloaded = await client.receive('vision_state')
    detail(reloaded, True, 'full', 1, pressure='nominal', reason='idle_reload')
    reload = transition('policy idle_reload on next image', cold, reloaded, True, min_mib=768)
    stage = await client.receive('stage')
    require(stage['stage'] == 'encode' and stage['unit_seq'] == 4, 'reload did not precede the next Encode')
    await client.receive('input_credit')
    row, _ = check_metrics(client.seen[begin:], 4, 'encoded')
    await finish(client, generation, 4)
    return dict(unload=unload, reload=reload, reloaded_frame=row)


async def pressure_ladder(client, pairs):
    generation, credit = await start(client, 'pressure-ladder', overlap=False, tier='full')
    begin = len(client.seen)
    nominal = await client.status(loaded=True, active=True, generation=generation)
    detail(nominal, True, 'full', 1, pressure='nominal', reason='user')
    for op, fields in [('set_vision_policy', {'throttled_stride': 1}), ('set_vision_policy', {'idle_unload_units': -1}),
                       ('set_vision_policy', {'auto_throttle_while_speaking': 1}), ('set_pressure', {'level': 'warm'})]:
        await client.send(op, generation=generation, **fields)
        require((await client.receive('rejected'))['op'] == op, f'invalid {op} was not rejected: {fields}')
    await client.send('set_pressure', generation=generation, level='fair')
    fair = await client.receive('vision_state')
    detail(fair, True, 'throttled', 3, pressure='fair', reason='pressure_fair')
    require('ms_transition' not in fair, 'Fair changed VPM residency')
    for seq, (pcm, image) in enumerate(pairs[:4], 1):
        await client.input_pcm(credit, pcm, flags=1, image=image)
        if seq == 4:
            stage = await client.receive('stage')
            require(stage['stage'] == 'encode' and stage['unit_seq'] == seq, f'expected in-flight Encode: {stage}')
            await client.send('set_pressure', generation=generation, level='serious')
            pending = await client.receive('vision_state')
            detail(pending, True, 'throttled', 3, pressure='fair', reason='pressure_fair')
            require(pending.get('pending') is True and 'ms_transition' not in pending, f'wrong pending pressure state: {pending}')
            serious = await client.receive('vision_state')
            detail(serious, False, 'audio_only', 0, pressure='serious', reason='pressure_serious')
            require(not serious.get('pending'), f'deferred pressure did not finish: {serious}')
            unload = transition('pressure_serious unload at Encode retirement', pending, serious, False, min_mib=768)
        credit = await client.receive('input_credit')
        check_metrics(client.seen[begin:], seq, 'encoded' if seq in (1, 4) else 'skipped_throttled')

    await client.input_pcm(credit, pairs[4][0], flags=1, image=pairs[4][1])
    credit = await client.receive('input_credit')
    _, audio = check_metrics(client.seen[begin:], 5, 'skipped_audio_only')
    await client.send('set_pressure', generation=generation, level='critical')
    critical = await client.receive('vision_state')
    detail(critical, False, 'audio_only', 0, pressure='critical', reason='pressure_critical')
    suspended = await client.receive('suspended')
    require(suspended['epoch'] == credit['epoch'] + 1 and suspended['kv'] == audio['kv'], f'critical drain lost KV: {suspended}')
    await client.send('resume', generation=generation)
    require((await client.receive('rejected'))['op'] == 'resume', 'resumed while still critical')

    after_suspend = len(client.seen)
    await client.send('set_pressure', generation=generation, level='nominal')
    recovered = await client.receive('vision_state')
    detail(recovered, True, 'full', 1, pressure='nominal', reason='pressure_recover')
    reload = transition('pressure_recover VPM reload (still suspended)', critical, recovered, True, min_mib=768)
    await client.status(loaded=True, active=True, generation=generation)
    # Even a push using the would-be new epoch cannot consume an input credit.
    await client.input_pcm(dict(credit, epoch=suspended['epoch']), pairs[5][0])
    require((await client.receive('rejected'))['op'] == 'push_unit'
            and not any(e['event'] in ('resumed', 'input_credit') for e in client.seen[after_suspend:]),
            'pressure recovery automatically resumed the session')
    await client.send('resume', generation=generation)
    resumed = await client.receive('resumed')
    require(resumed['epoch'] == suspended['epoch'] and resumed['kv'] == suspended['kv'], 'explicit resume lost retained KV')
    credit = await client.receive('input_credit')
    require(credit['epoch'] == resumed['epoch'] and credit['next_unit_seq'] == 6, f'wrong credit after resume: {credit}')
    await client.input_pcm(credit, pairs[5][0], flags=1, image=pairs[5][1])
    await client.receive('input_credit')
    check_metrics(client.seen[begin:], 6, 'encoded')
    await finish(client, generation, 6)
    print(f"PASS pressure ladder: full → throttled/3 → audio_only → suspended (epoch={suspended['epoch']}); "
          f"nominal stayed suspended, explicit resume retained KV={resumed['kv']['kv_used']} and restored image Encode", flush=True)
    return dict(nominal=nominal, fair=fair, serious=unload, critical=critical, suspended=suspended,
                recovered=reload, resumed=resumed)


async def run(args):
    require(sys.platform == 'darwin', 'macOS phys_footprint and Metal are required')
    assets = args.upstream / 'tools/omni/assets'
    pairs = fixtures(assets)
    root = args.output
    root.mkdir(exist_ok=True)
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
            await client.send('set_vision', enabled=False)
            state(await client.receive('vision_state'), False)
            adaptive = await full_trial(client, pairs, True, adaptive=True)
            for label, result in [('static full', overlap), ('adaptive speak_throttle', adaptive)]:
                speech = result['speaking_ms']
                print(f"A/B {label}: {result['wall_ms']:.3f} ms wall; speaking median {speech['median']:.3f} ms, "
                      f"max {speech['max']:.3f} ms (n={speech['n']})", flush=True)
            idle = await idle_policy(client, pairs)
            pressure = await pressure_ladder(client, pairs)
            await client.send('shutdown')
            await client.receive('bye')
            require(await asyncio.wait_for(proc.wait(), 5) == 0, 'Helper did not exit after shutdown')
        finally:
            if proc.returncode is None:
                proc.kill()
                await proc.wait()
    require(not list(work.iterdir()), 'Helper left files in working directory')
    summary = dict(idle_load=idle_load, idle_unload=idle_unload, ladder=tiers, full_serial=serial, full_overlap=overlap,
                   adaptive_overlap=adaptive, idle_policy=idle, pressure_ladder=pressure)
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
