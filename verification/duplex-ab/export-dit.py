#!/usr/bin/env python3
"""Export one fixed-shape DiT estimator step from the official MiniCPM-o 4.5 flow checkpoint."""
import argparse
import importlib.util
from contextlib import contextmanager
from pathlib import Path

import coremltools as ct
import numpy as np
import torch

FEATURE_SHAPE = (2, 80, 56)
OUTPUTS = ('feat', 'cnn_cache_out', 'att_cache_out')


def input_shapes(cache_frames, blocks=16):
    return {'x': FEATURE_SHAPE, 'mu': FEATURE_SHAPE, 't': (2,), 'spks': (2, 80), 'cond': FEATURE_SHAPE,
            'cnn_cache_in': (2 * blocks, 1024, 2), 'att_cache_in': (2 * blocks, 8, cache_frames, 128),
            'attn_mask': (2, 56, 56 + cache_frames)}


class Bridge(torch.nn.Module):
    def __init__(self, dit, cache_frames):
        super().__init__()
        self.dit = dit
        self.cache_frames = cache_frames

    def forward(self, x, mu, t, spks, cond, cnn_cache_in, att_cache_in, attn_mask):
        c = self.dit.t_embedder(t).unsqueeze(1)
        h = torch.cat((x, mu, spks.unsqueeze(-1).expand(-1, -1, 56), cond), 1)
        h = self.dit.in_proj(h.transpose(1, 2))
        next_cnn, next_att = [], []
        blocks = len(self.dit.blocks)
        cnn = cnn_cache_in.reshape(blocks, 2, 1024, 2)
        cache = att_cache_in.reshape(blocks, 2, 8, self.cache_frames, 128)
        for i, block in enumerate(self.dit.blocks):
            h, this_cnn, this_att = block.forward_chunk(h, c, cnn[i], cache[i], attn_mask)
            next_cnn.append(this_cnn)
            # The upstream estimator puts the newest tokens first.
            next_att.append(this_att[:, :, :self.cache_frames, :])
        return (self.dit.final_layer(h, c).transpose(1, 2),
                torch.cat(next_cnn, 0), torch.cat(next_att, 0))


def load_bridge(checkpoint, implementation, cache_frames=600, blocks=16):
    spec = importlib.util.spec_from_file_location('decoder_dit', implementation)
    source = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(source)
    state = torch.load(checkpoint, weights_only=True, map_location='cpu', mmap=True)
    prefix = 'decoder.estimator.'
    weights = {k.removeprefix(prefix): v for k, v in state.items() if k.startswith(prefix)}
    if not weights:
        raise ValueError(f'no {prefix} in checkpoint, first keys: {list(state)[:8]}')
    # Official flow.yaml at revision 503e7542. Keep weights strictly matched.
    dit = source.DiT(320, 80, mlp_ratio=4.0, depth=16, num_heads=8, head_dim=64, hidden_size=512)
    dit.load_state_dict(weights, strict=True)
    print(f'strictly loaded {len(weights)} official DiT tensors', flush=True)
    if blocks < 16:
        dit.blocks = dit.blocks[:blocks]
    return Bridge(dit, cache_frames).float().eval()


def decomposed_attention(q, k, v, *, attn_mask):
    # The pinned estimator has head_dim=64 and additive masking, no dropout.
    score = (q * 0.125) @ k.transpose(-1, -2)
    return torch.softmax(score + attn_mask, dim=-1) @ v


@contextmanager
def attention(mode):
    original = torch.nn.functional.scaled_dot_product_attention
    if mode == 'decomposed':
        torch.nn.functional.scaled_dot_product_attention = decomposed_attention
    try:
        yield
    finally:
        torch.nn.functional.scaled_dot_product_attention = original


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('checkpoint', type=Path)
    p.add_argument('implementation', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--attention', choices=('fused', 'decomposed'), default='fused',
                   help='compiler ablation; preserve all weights and the eight-input/three-output ABI')
    p.add_argument('--cache-frames', type=int, default=600,
                   help='diagnostic cache width; only 600 is compatible with the pinned full session')
    p.add_argument('--blocks', type=int, choices=(1, 16), default=16,
                   help='1: first official block only, with the same input/output projections; diagnostic, not speech')
    a = p.parse_args()
    if not 56 <= a.cache_frames <= 600:
        p.error('--cache-frames must be in 56..600')
    torch.set_num_threads(4)
    bridge = load_bridge(a.checkpoint, a.implementation, a.cache_frames, a.blocks)
    inputs = input_shapes(a.cache_frames, a.blocks)
    examples = tuple(torch.zeros(shape) for shape in inputs.values())  # trace inputs, not acceptance vectors
    with torch.inference_mode(), attention(a.attention):
        traced = torch.jit.trace(bridge, examples, check_trace=False)
    print('traced fixed single-step ABI, converting ML Program (FP16 compute, FP32 boundaries)', flush=True)
    model = ct.convert(traced, convert_to='mlprogram', minimum_deployment_target=ct.target.macOS15,
        inputs=[ct.TensorType(name=name, shape=shape, dtype=np.float32) for name, shape in inputs.items()],
        outputs=[ct.TensorType(name=name, dtype=np.float32) for name in OUTPUTS],
        compute_precision=ct.precision.FLOAT16, skip_model_load=True)
    model.user_defined_metadata.update(depth=str(a.blocks), chunk_size='56', max_cache_len=str(a.cache_frames),
                                       num_heads='8', head_dim='64', out_channels='80')
    model.save(str(a.output))
    print(a.output, flush=True)


if __name__ == '__main__':
    main()
