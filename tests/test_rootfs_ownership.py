"""The image build must not leave files owned by the account that built them (UID/GID 1000 on a developer
machine, 1001 on a GitHub-hosted runner) outside /home."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

FLASH = Path(__file__).resolve().parents[1] / 'bin/mo-62a-flash.sh'


def shell_functions(*names):
    text = FLASH.read_text()
    parts = []
    for name in names:
        start = text.index(f'{name}() {{')
        parts.append(text[start:text.index('\n}\n', start) + 3])
    return 'die() { echo "DIE: $*"; exit 3; }\n' + '\n'.join(parts)


@unittest.skipUnless(1000 <= os.getuid() <= 60000, 'runs as a regular account so the test tree has a regular owner')
class RootfsOwnershipTests(unittest.TestCase):
    def make_tree(self, directory):
        for name in ('usr/include/edgeai/app.h', 'etc/fstab', 'home/debian/notes'):
            path = Path(directory, name)
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('x\n')

    def run_shell(self, body, root):
        script = shell_functions('rootfs_regular_owner_entries', 'check_rootfs_ownership') + body
        return subprocess.run(['bash', '-c', script, 'test', root], capture_output=True, text=True)

    def test_lists_regular_owned_entries_outside_home(self):
        with tempfile.TemporaryDirectory() as directory:
            self.make_tree(directory)
            result = self.run_shell('\nROOTFS_MNT="$1" rootfs_regular_owner_entries\n', directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            listed = {path[len(directory):] for path in result.stdout.split('\0') if path}
            self.assertIn('/usr/include/edgeai/app.h', listed)
            self.assertIn('/etc/fstab', listed)
            self.assertFalse([path for path in listed if path == '/home' or path.startswith('/home/')])

    def test_check_fails_when_an_entry_is_left(self):
        with tempfile.TemporaryDirectory() as directory:
            self.make_tree(directory)
            result = self.run_shell('\nROOTFS_MNT="$1" check_rootfs_ownership\n', directory)
            self.assertEqual(result.returncode, 3)
            self.assertIn('still owned by a regular UID/GID', result.stdout)


@unittest.skipUnless(os.getuid() == 0, 'changes owners, so it needs root (run with sudo)')
class RootfsOwnershipRootTests(unittest.TestCase):
    def run_shell(self, body, root):
        script = shell_functions('rootfs_regular_owner_entries', 'normalize_rootfs_ownership',
                                 'check_rootfs_ownership') + body
        return subprocess.run(['bash', '-c', script, 'test', root], capture_output=True, text=True)

    def test_home_may_stay_with_the_user(self):
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory, 'home/debian')
            home.mkdir(parents=True)
            (home / 'notes').write_text('x\n')
            os.chown(home, 1000, 1000)
            os.chown(home / 'notes', 1000, 1000)
            result = self.run_shell('\nROOTFS_MNT="$1" check_rootfs_ownership\n', directory)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_runner_owned_entries_become_root(self):
        with tempfile.TemporaryDirectory() as directory:
            header = Path(directory, 'usr/include/edgeai/app.h')
            header.parent.mkdir(parents=True)
            header.write_text('x\n')
            for path in (header.parent, header):
                os.chown(path, 1001, 1001)
            nobody = Path(directory, 'var/lib/nobody-file')
            nobody.parent.mkdir(parents=True)
            nobody.write_text('x\n')
            os.chown(nobody, 65534, 65534)
            result = self.run_shell('\nROOTFS_MNT="$1" normalize_rootfs_ownership\n', directory)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual((header.stat().st_uid, header.stat().st_gid), (0, 0))
            self.assertEqual((header.parent.stat().st_uid, header.parent.stat().st_gid), (0, 0))
            self.assertEqual((nobody.stat().st_uid, nobody.stat().st_gid), (65534, 65534))


if __name__ == '__main__':
    unittest.main()
