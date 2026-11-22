# SPDX-FileCopyrightText: Copyright 2026 bbport contributors
# SPDX-License-Identifier: GPL-2.0-or-later
from paths import ROOT
import os
import subprocess
import tempfile
import unittest
from pathlib import Path


class InstallDependencyTests(unittest.TestCase):
    def run_install(self, unsatisfied):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            stubs = tmp / 'stubs'
            stubs.mkdir()
            log = tmp / 'sudo.log'
            (stubs / 'pacman').write_text(
                '#!/bin/sh\n[ "$1" = -T ] || exit 9\n'
                f'printf "%s" "{unsatisfied}"\n[ -z "{unsatisfied}" ] || exit 127\n')
            (stubs / 'sudo').write_text(f'#!/bin/sh\necho "$@" > "{log}"\nexit 42\n')
            for stub in stubs.iterdir():
                stub.chmod(0o755)
            env = dict(os.environ, PATH=f'{stubs}:{os.environ["PATH"]}', HOME=str(tmp),
                       XDG_DATA_HOME=str(tmp / 'share'))
            result = subprocess.run(['bash', str(ROOT / 'cachyborne-install.sh'), '--skip-build'],
                                    env=env, capture_output=True, text=True)
            return result, log.read_text().split() if log.exists() else None

    @unittest.skipUnless(Path('/etc/arch-release').exists(), 'installer requires Arch')
    def test_installs_only_unsatisfied_dependencies(self):
        result, sudo = self.run_install('boost\nmold\n')
        self.assertEqual(result.returncode, 42)
        self.assertEqual(sudo, ['pacman', '-Syu', '--needed', 'boost', 'mold'])

    @unittest.skipUnless(Path('/etc/arch-release').exists(), 'installer requires Arch')
    def test_provided_zlib_skips_pacman_transaction(self):
        result, sudo = self.run_install('')
        self.assertIsNone(sudo)
        self.assertNotIn('zlib', result.stderr)


if __name__ == '__main__':
    unittest.main()
