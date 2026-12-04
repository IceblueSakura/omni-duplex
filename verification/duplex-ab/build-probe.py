#!/usr/bin/env python3
"""Build throw-away diagnostic libomni copies using the completed stock/staged Ninja builds.

Never edits either checkout or the original binaries. Diagnostic dumps are for the
public WAV fixtures only, not timing. See README before using DYLD_LIBRARY_PATH.
"""
import argparse
import json
import shlex
import subprocess
from pathlib import Path


def once(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise ValueError(f'expected one pinned source anchor: {anchor[:90]}')
    return source.replace(anchor, replacement)


def build(tree, out, staged):
    out.mkdir()
    entries = json.loads((tree / 'compile_commands.json').read_text())
    key = '/omni_staged_engine.cpp' if staged else '/omni.cpp'
    entry, = (e for e in entries if e['file'].endswith(key))
    # The generated staged TU includes an upstream overlay followed by engine.inc.
    original = Path(entry['file'])
    source = original.read_text()
    if staged:
        overlay = tree / 'omni_private_overlay.cpp'
        source = once(source, f'#include "{overlay}"', overlay.read_text())
    source = '''#include <cstdio>
#include <cstdlib>
// Recording is mandatory: a failed or missing dump must not look like equality.
static void probe_write(const char* kind, unsigned i, const void* buf, size_t bytes) {
    char name[100]; std::snprintf(name,sizeof(name),"%s-%04u.bin",kind,i);
    FILE* f=std::fopen(name,"wb");
    if (!f || !buf || std::fwrite(buf,1,bytes,f)!=bytes || std::fclose(f)) std::abort();
}
''' + source
    apm = 'std::memcpy(result->embed, output_buffer.data(), output_buffer.size() * sizeof(float));'
    source = once(source, apm, apm + '\n    static unsigned ai=0; probe_write("apm",ai++,output_buffer.data(),output_buffer.size()*sizeof(float));')
    step = 'tmp = llama_loop_with_hidden_and_token(\n                ctx_omni, params, ctx_omni->ctx_sampler,'
    source = once(source,step,'''static unsigned step_id=0;
            const auto probe_id=step_id++;
            if (probe_id < 48) {
                const auto n=llama_vocab_n_tokens(llama_model_get_vocab(llama_get_model(ctx_omni->ctx_llama)));
                probe_write("logits",probe_id,llama_get_logits_ith(ctx_omni->ctx_llama,-1),n*sizeof(float));
            }
            '''+step)
    sampled = 'ctx_omni->n_past, hidden_states, sampled_token);'
    source = once(source,'                '+sampled,'                '+sampled+'''
            probe_write("token",probe_id,&sampled_token,sizeof(sampled_token));
            if (probe_id < 48 && hidden_states) probe_write("hidden",probe_id,hidden_states,llm_n_embd*sizeof(float));''')
    if not staged:
        gate = 'if (!duplex_do_prefill_one_fused(ctx_omni, params, packet, hidden_size))'
        source = once(source,gate,gate.replace('if (!','if (std::getenv("AB_SPLIT_PREFILL") || !'))
    cpp=out/'probe.cpp'; cpp.write_text(source)
    obj=out/'probe.o'; compile_cmd=shlex.split(entry['command']); compile_cmd[compile_cmd.index('-o')+1]=str(obj)
    compile_cmd[compile_cmd.index('-c')+1]=str(cpp)
    subprocess.run(compile_cmd,cwd=tree,check=True)
    commands=subprocess.check_output(['ninja','-t','commands','omni'],cwd=tree,text=True)
    link=shlex.split(commands.splitlines()[-1]); assert link[:2]==[':', '&&'] and link[-2:]==['&&', ':']
    link=link[2:-2]; link[link.index('-o')+1]=str(out/'libomni.dylib')
    old=Path(entry['output']).relative_to(tree);link[link.index(str(old))]=str(obj)
    subprocess.run(link,cwd=tree,check=True)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('stock','staged','output'):p.add_argument('--'+name,type=Path,required=True)
    a=p.parse_args();a.output.mkdir();root=a.output.resolve()
    build(a.stock.resolve(),root/'stock',False);build(a.staged.resolve(),root/'staged',True)
