#!/usr/bin/env python3
"""API fixtures never prove CPU frequency or physical safety."""
from pathlib import Path
import subprocess, tempfile

def make(root):
    cpu=root/'devices/system/cpu';cpu.mkdir(parents=True)
    (cpu/'online').write_text('0-7\n')
    for first in (0,4):
        p=cpu/f'cpufreq/policy{first}';p.mkdir(parents=True)
        fields={'affected_cpus':' '.join(map(str,range(first,first+4))),
                'related_cpus':' '.join(map(str,range(first,first+4))),
                'scaling_governor':'performance','scaling_min_freq':'300000',
                'scaling_max_freq':'1400000','scaling_cur_freq':'300000',
                'scaling_available_governors':'performance schedutil',
                'scaling_available_frequencies':'300000 600000 900000 1200000 1400000'}
        for n,v in fields.items():(p/n).write_text(v+'\n')
    t=root/'class/thermal/thermal_zone0';t.mkdir(parents=True)
    (t/'type').write_text('cpu-thermal\n');(t/'temp').write_text('35000\n')

with tempfile.TemporaryDirectory() as tmp:
    for case in ('success','hot','bad-mask','missing-governor','single-policy'):
        root=Path(tmp)/case;make(root);p=root/'devices/system/cpu/cpufreq/policy4'
        if case=='hot':(root/'class/thermal/thermal_zone0/temp').write_text('85000\n')
        if case=='bad-mask':(p/'affected_cpus').write_text('0 1 2 3\n')
        if case=='missing-governor':(p/'scaling_available_governors').write_text('performance\n')
        if case=='single-policy':(p/'scaling_governor').unlink()
        run=subprocess.run(['./accept-host','--fixture',str(root)],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        Path(f'fixture-{case}.log').write_text(run.stdout)
        assert run.returncode==(0 if case=='success' else 1),(case,run.stdout)
        for first in (0,4):
            q=root/f'devices/system/cpu/cpufreq/policy{first}'
            for n,v in [('scaling_min_freq','300000'),('scaling_max_freq','1400000'),('scaling_governor','performance')]:
                if (q/n).exists():assert (q/n).read_text().strip()==v,(case,n)
        print(f'API_FIXTURE case={case} rc={run.returncode} restoration=PASS')
