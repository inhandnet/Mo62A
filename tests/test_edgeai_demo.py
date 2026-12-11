"""Exercise camera status without opening any real hardware nodes."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class CameraStatusTests(unittest.TestCase):
    def test_status_excludes_internal_nodes_and_succeeds_with_usb_camera(self):
        source = (Path(__file__).resolve().parents[1] /
                  'board-support/rootfs-overlay/usr/local/bin/edgeai-demo').read_text()
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'dev').mkdir()
            (root / 'sys').mkdir()

            def add_node(number, name):
                (root / 'dev' / f'video{number}').touch()
                node = root / 'sys' / f'video{number}'
                node.mkdir()
                (node / 'name').write_text(name)

            for number, name in enumerate([
                'C&M Wave5 VPU decoder', 'C&M Wave5 VPU encoder',
                '30102000.ticsi2rx context 0', 'e5010 jpeg encoder',
            ]):
                add_node(number, name)
            script = root / 'edgeai-demo'
            script.write_text(source.replace('/dev/video*', str(root / 'dev/video*'))
                              .replace('/sys/class/video4linux/', str(root / 'sys') + '/')
                              .replace('/etc/csi-camera/csi-camera.conf', str(root / 'no-config')))

            def status():
                return subprocess.run(['bash', str(script), 'status'],
                                      text=True, capture_output=True, check=True).stdout

            self.assertIn('None found', status())
            self.assertNotIn('Wave5', status())
            add_node(9, 'USB Test Camera')
            output = status()
            self.assertIn('USB Test Camera', output)
            self.assertNotIn('Wave5', output)
            self.assertNotIn('None found', output)



class C7xLookupTests(unittest.TestCase):
    """The demos must reset the C7x DSP whatever remoteproc number it has."""

    def lookup(self, script_name, processors):
        source = (Path(__file__).resolve().parents[1] /
                  'board-support/rootfs-overlay/usr/local/bin' / script_name).read_text()
        lines = [line for line in source.splitlines() if line.startswith('RPROC=')]
        self.assertEqual(len(lines), 2)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for number, name in enumerate(processors):
                node = root / f'remoteproc{number}'
                node.mkdir()
                (node / 'name').write_text(name + '\n')
            code = '\n'.join(lines).replace('/sys/class/remoteproc/', str(root) + '/')
            result = subprocess.run(['bash', '-c', code + '\nprintf %s "$RPROC"'],
                                    text=True, capture_output=True, check=True).stdout
            return result.replace(str(root) + '/', '')

    def test_finds_the_dsp_after_the_mcu_r5f(self):
        for script in ('edgeai-demo', 'csi-camera-demo'):
            self.assertEqual(self.lookup(script, ['79000000.r5f', '7e000000.dsp', '78000000.r5f']),
                             'remoteproc1/state')
            self.assertEqual(self.lookup(script, ['7e000000.dsp', '79000000.r5f', '78000000.r5f']),
                             'remoteproc0/state')

    def test_no_dsp_gives_an_empty_path(self):
        for script in ('edgeai-demo', 'csi-camera-demo'):
            self.assertEqual(self.lookup(script, ['79000000.r5f', '78000000.r5f']), '')


if __name__ == '__main__':
    unittest.main()
