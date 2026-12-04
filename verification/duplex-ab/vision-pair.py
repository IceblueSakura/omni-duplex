#!/usr/bin/env python3
"""Paced real-model test: swap only the image for a fixed spoken color question."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import wave
import zlib

from run import trial


def png(path, rgb):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    pixels = (b'\0' + bytes(rgb) * 448) * 448
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', 448, 448, 8, 2, 0, 0, 0))
                     + chunk(b'IDAT', zlib.compress(pixels)) + chunk(b'IEND', b''))


def fixtures(directory):
    directory.mkdir()
    question = directory / 'question.wav'
    subprocess.run(['say', '-v', 'Tingting', '-r', '225', '-o', question, '--file-format=WAVE',
                    '--data-format=LEI16@16000', '画面是什么颜色？'], check=True)
    with wave.open(str(question), 'rb') as w:
        assert (w.getframerate(), w.getnchannels(), w.getsampwidth()) == (16000, 1, 2)
        audio = w.readframes(w.getnframes())
    if not any(audio) or len(audio) > 2 * 32000:
        raise ValueError('expected a non-silent question within two seconds')
    files = []
    for i, data in enumerate((audio[:32000], audio[32000:], b'')):
        f = directory / f'{i}.wav'
        with wave.open(str(f), 'wb') as w:
            w.setparams((1, 2, 16000, 0, 'NONE', 'not compressed')); w.writeframes(data.ljust(32000, b'\0'))
        files.append(f)
    for color, rgb in [('red', (255, 0, 0)), ('blue', (0, 0, 255))]:
        png(directory / (color + '.png'), rgb)
    return files[:2] + [files[2]] * 6


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('stock', 'staged', 'model', 'upstream', 'output'):
        p.add_argument('--' + k, required=True, type=lambda s: Path(s).resolve())
    a = p.parse_args(); a.prefix = False; a.output.mkdir()
    src = a.output / 'media'; inputs = fixtures(src)
    ref = a.upstream / 'tools/omni/assets/default_ref_audio/default_ref_audio.wav'
    for color, sides in [('none', 'AB'), ('red', 'BA'), ('blue', 'AB')]:
        for side in sides:
            label = f'{side}-{color}'; image = None if color == 'none' else src / (color + '.png')
            # Pair with the end of the spoken question. On the first unit alone
            # even the stock duplex model can legitimately keep listening.
            trial(label, a, side, False, inputs, ref, images={2: image} if image else {})
            events = [json.loads(x) for x in (a.output/label/'events.ndjson').read_text().splitlines()]
            answer = ''.join(e['text'] for e in events if e['event'] == 'decision')
            print(label, answer, flush=True)
            if image:
                wanted, other = ('红', '蓝') if color == 'red' else ('蓝', '红')
                if wanted not in answer or other in answer:
                    raise ValueError(f'{label}: answer did not identify the supplied color: {answer!r}')


if __name__ == '__main__':
    main()
