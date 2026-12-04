#!/usr/bin/env python3
"""Pair pinned upstream Metal/GGUF and Core ML DiT on identical real WAV input."""
import argparse
import json
import os
import re
import statistics
import wave
from pathlib import Path

from run import trial
from verify_native_audio import require


def result(directory, mode):
    log = (directory / 'debug.log').read_text()
    coreml = 'CoreML backend ready' in log and 't2m.ane.dit' in log
    require(coreml == (mode != 'metal') and 'falling back to GGUF DiT' not in log, 'did not exercise requested DiT backend')
    fields = re.findall(r'tokens=28 final=0 token2mel=([\d.]+)ms vocoder=([\d.]+)ms total=([\d.]+)ms audio=24000', log)
    require(len(fields) == 5, 'did not exercise five ordinary full windows')
    payloads = []
    for row in (directory / 'events.ndjson').read_text().splitlines():
        v = json.loads(row)
        if v['event'] in ('decision', 'audio'):
            v.pop('t')
            payloads.append(v)
    return ({**json.loads((directory / 'result.json').read_text()),
             **{key: statistics.median(map(float, col)) for key, col in zip(('token2mel_ms', 'vocoder_ms', 'window_ms'), zip(*fields))}},
            [v for v in payloads if v['event'] == 'decision'], [v for v in payloads if v['event'] == 'audio'])


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('output', 'stock', 'model', 'upstream', 'dit'):
        p.add_argument('--' + k, type=lambda s: Path(s).resolve(), required=True)
    p.add_argument('--rounds', type=int, default=5)
    p.add_argument('--compute-units', choices=('ane', 'cpu'), default='ane',
                   help='Core ML request (ane = CPUAndNeuralEngine); does not certify physical placement')
    a = p.parse_args()
    a.prefix = False
    require(a.dit.suffix == '.mlmodelc' and a.dit.is_dir(), 'run dit-preflight on a compiled model before A/B')
    assets = a.upstream / 'tools/omni/assets'
    a.output.mkdir()
    silence = a.output / 'silence.wav'
    with wave.open(str(silence), 'wb') as f:
        f.setparams((1, 2, 16000, 0, 'NONE', 'not compressed'))
        f.writeframes(bytes(32000))
    waveforms = [assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in (0, 1)] + [silence] * 6
    voice = assets / 'default_ref_audio/default_ref_audio.wav'
    os.environ['OMNI_T2W_PROFILE'] = '2'
    os.environ.pop('OMNI_T2W_DIT_PROF', None)  # per-prediction breakdown is a separate probe
    pairs = []
    for r in range(a.rounds):
        order = ('metal', a.compute_units)
        rows = {}
        for mode in order if r % 2 == 0 else reversed(order):
            if mode == 'metal':
                os.environ.pop('AB_DIT_MODEL', None)
            else:
                os.environ.update(AB_DIT_MODEL=str(a.dit), OMNI_T2W_DIT_COMPUTE_UNITS=mode)
            label = f'{r + 1:02}-{mode}'
            trial(label, a, 'A', False, waveforms, voice)
            rows[mode] = result(a.output / label, mode)
        require(rows['metal'][1:] == rows[a.compute_units][1:], 'DiT variants produced different decisions or PCM frame counts')
        pairs.append({mode: rows[mode][0] for mode in order})
        (a.output / 'pairs.json').write_text(json.dumps(pairs, indent=2) + '\n')
