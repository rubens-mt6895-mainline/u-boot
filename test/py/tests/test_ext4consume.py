# SPDX-License-Identifier: GPL-2.0+
"""One-shot flags must not modify checksummed ext4 metadata."""
from pathlib import Path
import subprocess

import pytest


@pytest.mark.boardspec('sandbox')
@pytest.mark.buildconfigspec('cmd_ext4_consume_flag')
@pytest.mark.requiredtool('mke2fs')
@pytest.mark.requiredtool('debugfs')
@pytest.mark.requiredtool('e2fsck')
def test_ext4consume(u_boot_config, tmp_path):
    root = tmp_path / 'tree'
    boot = root / 'boot'
    boot.mkdir(parents=True)
    (boot / 'flag').write_bytes(b'1\n')
    (boot / 'invalid').write_bytes(b'10')
    (boot / 'link').symlink_to('flag')
    image = tmp_path / 'cust.img'
    with image.open('wb') as f:
        f.truncate(16 * 1024 * 1024)
    subprocess.run(['mke2fs', '-q', '-t', 'ext4', '-b', '4096', '-d', root,
                    '-O', 'metadata_csum,metadata_csum_seed,orphan_file', image],
                   check=True)
    flag_block = int(subprocess.check_output(
        ['debugfs', '-R', 'bmap /boot/flag 0', image], stderr=subprocess.DEVNULL))
    expected = bytearray(image.read_bytes())
    offset = 4096 * flag_block
    assert expected[offset:offset + 2] == b'1\n'
    build = Path(u_boot_config.build_dir)
    for name, status in [('missing', 1), ('invalid', 1), ('link', 1),
                         ('flag', 0), ('flag', 1)]:
        command = (f'host bind 0 {image.name}; '
                   f'ext4consume host 0:0 /boot/{name}')
        result = subprocess.run([build / 'u-boot', '-d', build / 'dts/dt.dtb',
                                 '-c', command], cwd=tmp_path)
        assert result.returncode == status
        if status == 0:
            expected[offset] = ord('0')
        assert image.read_bytes() == expected
    subprocess.run(['e2fsck', '-fn', image], check=True)
