#!/usr/bin/env python3
"""Inventory real input manifests without changing their declared interfaces."""
import argparse
import hashlib
import json
import pathlib
import xml.etree.ElementTree as ET

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--input', type=pathlib.Path, required=True)
p.add_argument('--output', type=pathlib.Path, required=True)
a = p.parse_args()
files = []
for path in sorted(a.input.rglob('*.xml')):
    raw = path.read_bytes()
    root = ET.fromstring(raw)
    hals = []
    for hal in root.findall('hal'):
        hals.append({'name': hal.findtext('name'), 'format': hal.get('format', 'hidl'),
                     'versions': [v.text for v in hal.findall('version')],
                     'transport': hal.findtext('transport'),
                     'fqnames': [v.text for v in hal.findall('fqname')],
                     'interfaces': [{'name': v.findtext('name'),
                                     'instances': [i.text for i in v.findall('instance')]}
                                    for v in hal.findall('interface')]})
    files.append({'path': path.relative_to(a.input).as_posix(),
                  'sha256': hashlib.sha256(raw).hexdigest(), 'type': root.tag,
                  'attributes': root.attrib, 'hals': hals})
report = {'scope': 'read-only inventory of original Android12 vendor VINTF input',
          'target_android_minimum': 15, 'target_compatibility_verified': False,
          'file_count': len(files), 'files': files}
a.output.parent.mkdir(parents=True, exist_ok=True)
a.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8', newline='\n')
print(json.dumps({'file_count': len(files),
                  'hal_declarations': sum(len(f['hals']) for f in files),
                  'manifest_levels': [{'path': f['path'], 'target-level': f['attributes'].get('target-level')}
                                      for f in files if f['type'] == 'manifest'],
                  'target_compatibility_verified': False}, indent=2))
