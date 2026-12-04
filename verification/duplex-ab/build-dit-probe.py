#!/usr/bin/env python3
"""Build a throw-away Core ML bridge with signposts and real prediction I/O capture.

Use only public offline WAV fixtures for capture. No writes to the stock build.
"""
import argparse
import shlex
import subprocess
from pathlib import Path


def replace(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise ValueError(f'pinned bridge anchor changed: {anchor}')
    return source.replace(anchor, replacement)


def build(tree, output):
    output.mkdir()
    commands = subprocess.check_output(['ninja', '-t', 'commands', 'omni'], cwd=tree, text=True).splitlines()
    command, = (shlex.split(line) for line in commands if ' -c ' in line and line.endswith('/coreml_t2w_dit.mm'))
    source_path = Path(command[command.index('-c') + 1])
    source = '''#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <os/signpost.h>

static void dump_fp32(const std::filesystem::path& directory, const char* name, const float* data, size_t count) {
    FILE* file = std::fopen((directory / name).c_str(), "wb");
    if (!file || std::fwrite(data, sizeof(float), count, file) != count || std::fclose(file)) std::abort();
}
''' + source_path.read_text()
    predict = 'id<MLFeatureProvider> result = [ctx->model predictionFromFeatures:provider error:&err];'
    source = replace(source, predict, '''static os_log_t predictions = os_log_create("org.omni-duplex.dit-probe", OS_LOG_CATEGORY_POINTS_OF_INTEREST);
        auto signpost = os_signpost_id_generate(predictions);
        os_signpost_interval_begin(predictions, signpost, "DiT predict");
        ''' + predict + '''
        os_signpost_interval_end(predictions, signpost, "DiT predict");''')
    count = 'ctx->n_calls++;'
    source = replace(source, count, '''if (const char* dir = std::getenv("OMNI_DIT_CAPTURE")) {
            // First step of the first window, and a nonzero timestep with warmed streaming caches.
            if (ctx->n_calls == 0 || ctx->n_calls == 6) {
                auto path = std::filesystem::path(dir) / std::to_string(ctx->n_calls);
                if (!std::filesystem::create_directory(path)) std::abort();
                size_t nf, nt, ns, nc, na, nm;
                if (t2w_dit_predict_buffer_sizes(h, &nf, &nt, &ns, &nc, &na, &nm)) std::abort();
                dump_fp32(path, "in_x.bin", x, nf);
                dump_fp32(path, "in_mu.bin", mu, nf);
                dump_fp32(path, "in_t.bin", t, nt);
                dump_fp32(path, "in_spks.bin", spks, ns);
                dump_fp32(path, "in_cond.bin", cond, nf);
                dump_fp32(path, "in_cnn_cache.bin", cnn_cache_in, nc);
                dump_fp32(path, "in_att_cache.bin", att_cache_in, na);
                dump_fp32(path, "in_attn_mask.bin", attn_mask, nm);
                dump_fp32(path, "ref_feat.bin", feat_out, nf);
                dump_fp32(path, "ref_cnn_cache.bin", cnn_cache_out, nc);
                dump_fp32(path, "ref_att_cache.bin", att_cache_out, na);
            }
        }
        ''' + count)
    src = output / source_path.name
    src.write_text(source)
    obj = output / 'probe.o'
    command[command.index('-c') + 1] = str(src)
    i = command.index('-o') + 1
    old, command[i] = command[i], str(obj)
    command[command.index('-MT') + 1] = str(obj)
    command[command.index('-MF') + 1] = str(obj) + '.d'
    command += ['-iquote', str(source_path.parent)]  # retain original quoted-header lookup
    subprocess.run(command, cwd=tree, check=True)
    link = shlex.split(commands[-1])
    if link[:2] != [':', '&&'] or link[-2:] != ['&&', ':']:
        raise ValueError('unexpected Ninja link command')
    link = link[2:-2]
    link[link.index('-o') + 1] = str(output / 'libomni.dylib')
    link[link.index(old)] = str(obj)
    subprocess.run(link, cwd=tree, check=True)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--stock', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    a = p.parse_args()
    build(a.stock.resolve(), a.output.resolve())
