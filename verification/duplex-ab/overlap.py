#!/usr/bin/env python3
"""Compare serial and CPU vocoder/APM overlap using the same staged worker and weights."""
import argparse
import json
import wave
from pathlib import Path

from run import trial
from verify_native_audio import require


def events(path):
    return [json.loads(line) for line in path.read_text().splitlines()]


def trial_outputs(directory):
    wire = events(directory / 'events.ndjson')
    outputs = [{k: v for k, v in e.items() if k != 't'}
               for e in wire if e['event'] in ('decision', 'audio', 'closed')]
    # Match the overlapping jobs by ID; a stage start must occur between the
    # previous T2W submission and retirement. This is not physical GPU overlap.
    t2w_id = None
    count = 0
    for row in events(directory / 'run/runtime.ndjson'):
        e = row['event']
        if e['kind'] == 'StartT2w':
            t2w_id = e['id']
        elif e['kind'] == 'CompleteT2w':
            t2w_id = None
        elif e['kind'] == 'StartEncode' and t2w_id is not None:
            require(e['id'] == t2w_id + 1, 'encoded out of order while T2W outstanding')
            count += 1
    return outputs, (directory / 'run/reply.wav').read_bytes(), count


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('output', 'staged', 'model', 'upstream'):
        p.add_argument('--' + k, type=lambda s: Path(s).resolve(), required=True)
    p.add_argument('--rounds', type=int, default=5)
    p.add_argument('--units', type=int, choices=(12, 24, 60), default=24)
    a = p.parse_args()
    a.prefix = False
    a.output.mkdir()
    assets = a.upstream / 'tools/omni/assets'
    quiet = a.output / 'silence.wav'
    with wave.open(str(quiet), 'wb') as f:
        f.setparams((1, 2, 16000, 0, 'NONE', 'not compressed'))
        f.writeframes(bytes(32000))
    inputs = ([assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in (0, 1)] + [quiet] * 10) * (a.units // 12)
    reference = assets / 'default_ref_audio/default_ref_audio.wav'
    pairs = []
    for r in range(a.rounds):
        pair = {}
        for overlap in ((False, True) if r % 2 == 0 else (True, False)):
            label = f'{r + 1:02}-' + ('overlap' if overlap else 'serial')
            trial(label, a, 'B', False, inputs, reference, staged_args=['--overlap-encode'] if overlap else [])
            pair[overlap] = a.output / label
        serial, wav, n = trial_outputs(pair[False]); parallel, pcm, m = trial_outputs(pair[True])
        require(serial == parallel and wav == pcm, 'matching load changed text, audio event ranges or PCM')
        require(n == 0, 'serial control started more than one job')
        pairs.append({mode: {**json.loads((d / 'result.json').read_text()), 'encode_during_t2w': m if mode == 'overlap' else 0}
                      for mode, d in [('serial', pair[False]), ('overlap', pair[True])]})
        print(f'pair {r + 1}: decisions/PCM identical, {m} lookahead jobs', flush=True)
    require(any(pair['overlap']['encode_during_t2w'] for pair in pairs), 'no overlapped admission exercised')
    (a.output / 'pairs.json').write_text(json.dumps(pairs, indent=2) + '\n')
