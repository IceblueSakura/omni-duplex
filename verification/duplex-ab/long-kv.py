#!/usr/bin/env python3
"""Pace public audio fixtures through the rolling worker and check real KV slides."""
import argparse
import json
from pathlib import Path
import wave

from run import trial
from verify_native_audio import require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('output', 'staged', 'upstream', 'model'):
        parser.add_argument('--' + key, type=lambda s: Path(s).resolve(), required=True)
    parser.add_argument('--units', type=int, default=610, help='one-second units; default: 610')
    parser.add_argument('--kv-high-water', type=int, help='override both watermarks for a short smoke')
    parser.add_argument('--kv-low-water', type=int)
    args = parser.parse_args()
    if args.units < 12:
        parser.error('--units must be at least 12')
    high, low = args.kv_high_water, args.kv_low_water
    if (high is None) != (low is None):
        parser.error('set both watermarks, or neither')
    args.output.mkdir()
    args.prefix = False

    assets = args.upstream / 'tools/omni/assets'
    silence = args.output / 'silence.wav'
    with wave.open(str(silence), 'wb') as wav:
        wav.setparams((1, 2, 16000, 0, 'NONE', 'not compressed'))
        wav.writeframes(bytes(32000))
    fixtures = [assets / f'test_case/audio_test_case/audio_test_case_{i:04}.wav' for i in range(2)] + [silence] * 10
    inputs = [fixtures[i % len(fixtures)] for i in range(args.units)]
    options = ['--overlap-encode']
    if high is not None:
        options += ['--kv-high-water', str(high), '--kv-low-water', str(low)]
    reference = assets / 'default_ref_audio/default_ref_audio.wav'
    trial('long-kv', args, 'B', False, inputs, reference, staged_args=options, rolling_ledger=True)

    run = args.output / 'long-kv'
    with (run / 'events.ndjson').open() as log:
        events = [json.loads(line) for line in log]
    decisions = [e for e in events if e['event'] == 'decision']
    require([e['id'] for e in decisions] == list(range(1, args.units + 1)), 'missing or reordered input decisions')
    kv = [e['kv'] for e in decisions]
    prefix = kv[0]['kv_system_preserved']
    high = kv[0]['kv_capacity'] - 256 if high is None else high
    low = high - 512 if low is None else low
    require(all(r['kv_system_preserved'] == prefix and 0 < prefix <= r['kv_used'] <= high < r['kv_capacity']
                for r in kv), 'invalid KV watermarks or system prefix')
    drops = [(decisions[i]['id'], after['kv_used']) for i, (before, after) in enumerate(zip(kv, kv[1:]), 1)
             if before['dropped_turns'] < after['dropped_turns']]
    require(drops and all(used <= low for _, used in drops), 'no real completed-turn slide to the low watermark')
    result = json.loads((run / 'result.json').read_text())
    summary = dict(units=args.units, preserved=prefix, dropped_turns=kv[-1]['dropped_turns'],
                   dropped_units=kv[-1]['dropped_units'], completed_turn_slide_points=drops,
                   decision_p95_s=result['decision_p95_s'], pending_decisions_peak=result['pending_decisions_peak'],
                   follows_1s_p95=result['decision_p95_s'] <= 1.0)
    (args.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary), flush=True)


if __name__ == '__main__':
    main()
