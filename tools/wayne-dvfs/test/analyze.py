from pathlib import Path
import re,json,statistics,sys
p=Path(sys.argv[1]);s=p.read_text(errors='strict')
assert 'WAYNE37 start vm=0' in s
assert 'RESULT mode=PHYSICAL rc=0 restored=1 stopped=0' in s
assert 'MULTICORE workers=8 rc=0' in s
assert not any(x in s for x in ['Kernel panic','Oops:','BUG:','INCOMPLETE_KERNEL_LOG','READBACK_FAIL','WRITE_FAIL'])
pat=r'PMU phase=(\S+) cpu=(\d+) sample=(\d+) target=(\d+) cycles=(\d+) enabled_ns=(\d+) running_ns=(\d+) khz=(\d+)'
rows=[]
for m in re.finditer(pat,s):
 phase=m[1];cpu,sample,target,cycles,en,run,khz=map(int,m.groups()[1:])
 assert en==run and run>0 and cycles*1000000//run==khz
 if target:assert abs(khz-target)/target<0.01
 rows.append(dict(phase=phase,cpu=cpu,sample=sample,target_khz=target,measured_khz=khz))
assert len(rows)==24,len(rows)
for cpu in [0,4]:
 for phase in [f'fixed-p{cpu}-{i}' for i in range(3)]+['schedutil-load']:
  r=[x for x in rows if x['cpu']==cpu and x['phase']==phase]
  assert [x['sample'] for x in r]==[0,1,2]
for cpu in [0,4]:
 idle=re.findall(rf'LOW_DUTY cpu={cpu} sample=(\d+) khz=(\d+)',s)
 assert len(idle)==20 and all(int(x[1])==300000 for x in idle)
 assert f'RESTORE policy{cpu} limits=0 governor=0' in s
temps=[int(x) for x in re.findall(r'millideg=(\d+)',s)]
assert temps and max(temps)<85000
report={'physical_result':'PASS','kernel':'official GKI 6.12.92','pmu_windows':rows,'low_duty_request_khz':300000,'low_duty_is_independent_pmu':False,'eight_workers':'PASS','max_recorded_temperature_millideg':max(temps),'restore':'PASS','remaining':'Android desktop integration, sustained and thermal-limit testing'}
out=p.with_name('analysis.json');out.write_text(json.dumps(report,indent=2)+'\n')
print('PASS 24 independent PMU windows, 40 low-duty sysfs requests, two policies, schedutil, eight workers, restoration; maxC=',max(temps)/1000)
