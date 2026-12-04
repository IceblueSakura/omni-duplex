#!/usr/bin/env python3
"""Compare frozen, real DiT calls across PyTorch FP32 and compiled Core ML CPU paths."""
import argparse
import json
import runpy
from pathlib import Path

import coremltools as ct
import numpy as np
import torch


def diff(reference, actual):
    if reference.shape != actual.shape or not np.isfinite(actual).all() or not np.isfinite(reference).all():
        raise ValueError(f'invalid result: expected finite {reference.shape}, got {actual.shape}')
    delta = np.subtract(reference, actual, dtype=np.float64)
    rms = np.sqrt(np.mean(np.square(delta)))
    return {'max_abs': float(np.max(np.abs(delta))), 'rms': float(rms),
            'rel_rms': float(rms / np.sqrt(np.mean(np.square(reference, dtype=np.float64))))}


def load(path, shape):
    return np.fromfile(path, dtype='<f4').reshape(shape)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for k in ('checkpoint', 'implementation', 'vectors', 'fused', 'decomposed', 'report'):
        p.add_argument('--' + k, type=Path, required=True)
    a = p.parse_args()
    exp = runpy.run_path(str(Path(__file__).with_name('export-dit.py')))
    inputs, outputs = exp['input_shapes'](600), exp['OUTPUTS']
    record_names = {'cnn_cache_in': 'cnn_cache', 'att_cache_in': 'att_cache'}
    ref_names = {'feat': 'feat', 'cnn_cache_out': 'cnn_cache', 'att_cache_out': 'att_cache'}
    torch.set_num_threads(4)
    bridge = exp['load_bridge'](a.checkpoint, a.implementation)
    models = {k: ct.models.CompiledMLModel(str(getattr(a, k)), compute_units=ct.ComputeUnit.CPU_ONLY)
              for k in ('fused', 'decomposed')}
    report = {}
    for label in ('0', '6'):
        directory = a.vectors / label
        record = {k: load(directory / f'in_{record_names.get(k, k)}.bin', shape) for k, shape in inputs.items()}
        tensors = tuple(torch.from_numpy(x) for x in record.values())
        with torch.inference_mode():
            ref = dict(zip(outputs, (x.numpy() for x in bridge(*tensors)), strict=True))
            with exp['attention']('decomposed'):
                math = dict(zip(outputs, (x.numpy() for x in bridge(*tensors)), strict=True))
        cxx_ref = {k: load(directory / f'ref_{ref_names[k]}.bin', ref[k].shape) for k in outputs}
        res = {f: model.predict(record) for f, model in models.items()}
        pairs = {'torch_fused_vs_decomposed': (ref, math), 'cpp_capture_vs_coreml_fused': (cxx_ref, res['fused']),
                 'coreml_fused_vs_decomposed': (res['fused'], res['decomposed']),
                 'torch_fused_vs_coreml_fused': (ref, res['fused']), 'torch_fused_vs_coreml_decomposed': (ref, res['decomposed'])}
        report[label] = {'flow_timestep': record['t'].tolist(), 'diffs': {
            name: {k: diff(first[k], second[k]) for k in outputs} for name, (first, second) in pairs.items()}}
    a.report.write_text(json.dumps(report, indent=2, allow_nan=False) + '\n')


if __name__ == '__main__':
    main()
