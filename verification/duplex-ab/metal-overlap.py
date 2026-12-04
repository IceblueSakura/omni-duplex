#!/usr/bin/env python3
"""Intersect target-process Metal Active intervals with sampled HiFi-GAN eval stacks.

Input: a single-run trace's --toc and XML exports of metal-gpu-intervals and
time-profile. Timestamps are relative nanoseconds. Samples are points, not durations.
"""
import argparse
import bisect
import json
import xml.etree.ElementTree as ET
from collections import Counter


def records(path):
    root=ET.parse(path)
    by_id={e.attrib['id']:e for e in root.iter() if 'id' in e.attrib}
    def resolve(e):
        return by_id[e.attrib['ref']] if 'ref' in e.attrib else e
    keys=[c.findtext('mnemonic') for c in root.findall('.//schema/col')]
    for row in root.iter('row'):
        yield dict(zip(keys,map(resolve,row),strict=True)),resolve


def measure(toc,gpu,cpu):
    pid=ET.parse(toc).find('.//target/process').attrib['pid']
    channels=Counter(); periods=[]
    for row,res in records(gpu):
        if row['process'].tag=='sentinel': continue  # unattributed driver event
        if res(row['process'].find('pid')).text!=pid or row['state'].text!='Active': continue
        t=int(row['start'].text);periods.append((t,t+int(row['duration'].text)));channels[row['channel-name'].text]+=1
    union=[]
    for t,end in sorted(periods):
        if not union or t>union[-1][1]:union.append([t,end])
        else: union[-1][1]=max(end,union[-1][1])
    if not union:raise ValueError('no Metal Active intervals attributed to target')
    starts=[t for t,_ in union]; times=[];overlap=[]
    for row,res in records(cpu):
        if res(row['process'].find('pid')).text!=pid:continue
        frames=[res(f).get('name','') for f in row['stack'].findall('frame')]
        if not any('voc_hg2_runner_eval_stream(' in name for name in frames):continue
        t=int(row['time'].text);times.append(t);i=bisect.bisect_right(starts,t)-1
        if i>=0 and t<union[i][1]:overlap.append(t)
    if not times:raise ValueError('no attributed vocoder samples')
    return dict(pid=pid, gpu_active_rows_by_channel=channels,gpu_active_union_ms=sum(e-t for t,e in union)/1e6,
                vocoder_cpu_samples=len(times), intersect_target_gpu_active=len(overlap))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for k in ('toc','gpu','cpu'):p.add_argument(k)
    a=p.parse_args(); print(json.dumps(measure(a.toc,a.gpu,a.cpu),indent=2))
