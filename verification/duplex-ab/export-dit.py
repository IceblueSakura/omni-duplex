#!/usr/bin/env python3
"""Export one fixed-shape DiT estimator step from the official MiniCPM-o 4.5 flow checkpoint."""
import argparse
import importlib.util
from pathlib import Path

import coremltools as ct
import numpy as np
import torch

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('checkpoint', type=Path)
p.add_argument('implementation', type=Path)
p.add_argument('output', type=Path)
a = p.parse_args()
spec = importlib.util.spec_from_file_location('decoder_dit', a.implementation)
source = importlib.util.module_from_spec(spec)
spec.loader.exec_module(source)


class Bridge(torch.nn.Module):
    def __init__(self, state):
        super().__init__()
        # Official flow.yaml at revision 503e7542. Keep weights strictly matched.
        self.dit = source.DiT(320, 80, mlp_ratio=4.0, depth=16, num_heads=8, head_dim=64, hidden_size=512)
        self.dit.load_state_dict(state, strict=True)

    def forward(self, x, mu, t, spks, cond, cnn_cache_in, att_cache_in, attn_mask):
        c = self.dit.t_embedder(t).unsqueeze(1)
        h = torch.cat((x, mu, spks.unsqueeze(-1).expand(-1, -1, 56), cond), 1)
        h = self.dit.in_proj(h.transpose(1, 2))
        next_cnn, next_att = [], []
        cnn = cnn_cache_in.reshape(16, 2, 1024, 2)
        cache = att_cache_in.reshape(16, 2, 8, 600, 128)
        for i, block in enumerate(self.dit.blocks):
            h, this_cnn, this_att = block.forward_chunk(h, c, cnn[i], cache[i], attn_mask)
            next_cnn.append(this_cnn)
            # The upstream estimator puts the newest tokens first.
            next_att.append(this_att[:, :, :600, :])
        return (self.dit.final_layer(h, c).transpose(1, 2),
                torch.cat(next_cnn, 0), torch.cat(next_att, 0))


def main():
    torch.set_num_threads(4)
    state = torch.load(a.checkpoint, weights_only=True, map_location='cpu', mmap=True)
    prefix = 'decoder.estimator.'
    weights = {k.removeprefix(prefix): v for k, v in state.items() if k.startswith(prefix)}
    if not weights:
        raise ValueError(f'no {prefix} in checkpoint, first keys: {list(state)[:8]}')
    bridge = Bridge(weights).float().eval()
    print(f'strictly loaded {len(weights)} official DiT tensors', flush=True)
    feat = (2, 80, 56)
    features = {'x': feat, 'mu': feat, 't': (2,), 'spks': (2, 80), 'cond': feat,
                'cnn_cache_in': (32, 1024, 2), 'att_cache_in': (32, 8, 600, 128), 'attn_mask': (2, 56, 656)}
    examples = tuple(torch.zeros(shape) for shape in features.values())  # trace inputs, not acceptance vectors
    with torch.inference_mode():
        traced = torch.jit.trace(bridge, examples, check_trace=False)
    print('traced fixed single-step ABI, converting ML Program (FP16 compute, FP32 boundaries)', flush=True)
    model = ct.convert(traced, convert_to='mlprogram', minimum_deployment_target=ct.target.macOS15,
        inputs=[ct.TensorType(name=name, shape=shape, dtype=np.float32) for name, shape in features.items()],
        outputs=[ct.TensorType(name=name, dtype=np.float32) for name in ('feat', 'cnn_cache_out', 'att_cache_out')],
        compute_precision=ct.precision.FLOAT16, skip_model_load=True)
    model.user_defined_metadata.update(depth='16', chunk_size='56', max_cache_len='600', num_heads='8', head_dim='64', out_channels='80')
    model.save(str(a.output))
    print(a.output, flush=True)


if __name__ == '__main__':
    main()
