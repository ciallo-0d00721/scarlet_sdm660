#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prepare the pinned ACK MSM driver for an external Wayne vendor-module build."""
import argparse
from pathlib import Path
import re
import shutil


def extract(code, declaration):
    match = re.search(r'^' + declaration + r'.*?^}[;]?$', code, re.M | re.S)
    if match is None:
        raise ValueError(f'Pinned ACK declaration missing: {declaration}')
    return match.group() + '\n'


def add_local_helpers(drm, module):
    display = drm / 'display'
    symbols = {'drm_dp_link_rate_to_bw_code'}
    export = re.compile(r'^EXPORT_SYMBOL(?:_GPL)?\((\w+)\);\n', re.M)
    objects = []

    def write(name, code):
        (module / f'{name}.c').write_text(code)
        objects.append(f'{name}.o')

    dp = (display / 'drm_dp_helper.c').read_text()
    write('wayne_dp_rate', dp[:dp.index('#include')] +
          '#include <drm/display/drm_dp_helper.h>\n\n' +
          extract(dp, r'u8 drm_dp_link_rate_to_bw_code\('))

    for helper in ('drm_dsc_helper', 'drm_bridge_connector'):
        code = (display / f'{helper}.c').read_text()
        symbols.update(export.findall(code))
        write(f'wayne_{helper}', export.sub('', code))

    connectors = {
        'drm_hdmi_state_helper': ('void', '__drm_atomic_helper_connector_hdmi_reset', ()),
        'drm_hdcp_helper': ('int', 'drm_connector_attach_content_protection_property',
                            ('drm_cp_enum_list', 'drm_hdcp_content_type_enum_list')),
    }
    for filename, (ctype, symbol, tables) in connectors.items():
        code = (display / f'{filename}.c').read_text()
        include_end = max(m.end() for m in re.finditer(r'^#include.*$', code, re.M))
        body = [extract(code, rf'static struct drm_prop_enum_list {table}\[\] = \{{') for table in tables]
        body.append(extract(code, rf'{ctype} {symbol}\('))
        write(f'wayne_{symbol.lstrip("_")}', code[:include_end] + '\n\n' + '\n'.join(body))
        symbols.add(symbol)

    # Keep upstream implementations private to this module. The GKI keeps its
    # own exports and symbol allowlist, and the vendor module uses neither here.
    with (module / 'Makefile').open('a') as config:
        config.write('\nmsm-y += ' + ' '.join(objects) + '\n')
        config.write(f'ccflags-y += -I{drm}\n')
        for symbol in sorted(symbols):
            config.write(f'ccflags-y += -D{symbol}=wayne_{symbol.lstrip("_")}\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ack_source', type=Path)
    parser.add_argument('module_directory', type=Path)
    args = parser.parse_args()
    drm = args.ack_source.resolve() / 'drivers/gpu/drm'
    module = args.module_directory.resolve()
    shutil.copytree(drm / 'msm', module)

    snapshot = module / 'disp/msm_disp_snapshot.h'
    code = snapshot.read_text()
    relative_header = '../../../drm_crtc_internal.h'
    if code.count(relative_header) != 1:
        raise ValueError('Expected the pinned snapshot header include')
    snapshot.write_text(code.replace(relative_header, 'drm_crtc_internal.h'))
    add_local_helpers(drm, module)


if __name__ == '__main__':
    main()
