#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import sys,subprocess
cache,out=map(Path,sys.argv[1:]);driver=Path(__file__).resolve().parent/'driver'
crc={};allowed=set((cache/'abi_symbollist.raw').read_text().split())|{'module_layout'}
for p in (cache/'vmlinux.symvers',out/'Module.symvers',driver/'Module.symvers'):
 for line in p.read_text().splitlines():
  f=line.split();crc[f[1]]=f[0]
  if p==driver/'Module.symvers' or f[2] in {'drivers/soc/qcom/smem','drivers/firmware/qcom/qcom-scm','drivers/firmware/qcom/qcom_tzmem'}:allowed.add(f[1])
for p in sorted(driver.glob('*.ko')):
 v={x[1]:x[0] for x in map(str.split,subprocess.check_output(['modprobe','--show-modversions',str(p)],text=True).splitlines())}
 assert not v.keys()-allowed,(p.name,v.keys()-allowed)
 assert all(crc.get(k)==x for k,x in v.items()),p.name
 print('PASS KMI',p.name,len(v))
