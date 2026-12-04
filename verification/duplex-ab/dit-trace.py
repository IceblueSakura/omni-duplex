#!/usr/bin/env python3
"""Correlate fixed DiT prediction signposts with same-trace ANE intervals.

The hardware table has no PID; report labels, not a device placement verdict.
"""
import argparse
import collections
import json
import xml.etree.ElementTree as ET


def records(path):
    root = ET.parse(path)
    by_id = {e.attrib['id']: e for e in root.iter() if 'id' in e.attrib}
    def resolve(e):
        return by_id[e.attrib['ref']] if 'ref' in e.attrib else e
    keys = [c.findtext('mnemonic') for c in root.findall('.//schema/col')]
    for row in root.iter('row'):
        yield dict(zip(keys, map(resolve, row), strict=True)), resolve


def measure(toc, signposts, hardware):
    expected_pid = ET.parse(toc).find('.//target/process').attrib['pid']
    start, spans, seen = {}, [], set()
    for row, resolve in records(signposts):
        if row['subsystem'].text != 'org.omni-duplex.dit-probe' or row['name'].text != 'DiT predict':
            continue
        if resolve(row['process'].find('pid')).text != expected_pid:
            continue
        kind = row['event-type'].text
        key, t = row['identifier'].text, int(row['time'].text)
        # Core ML + Points of Interest can export the same event twice.
        if (kind, key, t) in seen:
            continue
        seen.add((kind, key, t))
        if kind == 'Begin':
            if key in start:
                raise ValueError('duplicate signpost begin')
            start[key] = t
        elif kind == 'End':
            spans.append((start.pop(key), t))
    if start or not spans or any(t1 <= t0 for t0, t1 in spans):
        raise ValueError('missing or unpaired DiT predict signposts')
    labels, intersecting = collections.Counter(), collections.Counter()
    count = set()
    for row, _ in records(hardware):
        if row['state'].text != 'Active':
            continue
        t0 = int(row['start'].text)
        t1 = t0 + int(row['duration'].text)
        label = ' '.join(row['event-label'].get('fmt', '').split())
        labels[label] += 1
        overlap = {i for i, (p0, p1) in enumerate(spans) if p0 < t1 and t0 < p1}
        if overlap:
            intersecting[label] += 1
            count.update(overlap)
    return {'predict_intervals': len(spans), 'predictions_intersecting_any_ane_row': len(count),
            'ane_labels': labels, 'intersecting_ane_labels': intersecting}


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('toc', 'signposts', 'hardware'):
        p.add_argument(k)
    a = p.parse_args()
    print(json.dumps(measure(a.toc, a.signposts, a.hardware), indent=2))
