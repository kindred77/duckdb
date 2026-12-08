import os
from pathlib import Path
import tempfile
import unittest

import package_build


class TestPackageBuildLicenses(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.previous_directory = Path.cwd()
        self.addCleanup(os.chdir, self.previous_directory)
        os.chdir(self.temporary.name)
        self.project_license = b'Current project copyright\nComplete project terms\n'
        self.write('LICENSE', self.project_license)

    def write(self, name, data):
        path = Path(name)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def test_only_included_components_supply_notices(self):
        source = self.write('third_party/included/include/value.hpp', b'header')
        notices = {
            'LICENSE': b'original copyright and grant\n',
            'NOTICE.txt': b'original attribution\n',
            'NOTICES': b'additional attributions\n',
            'license-MIT': b'an alternate license\n',
            'COPYING.extra': b'additional terms\n',
            'nested/LICENSE': b'nested dependency grant\n',
        }
        for name, content in notices.items():
            self.write('third_party/included/' + name, content)
        self.write('third_party/included/README.md', b'not a notice carrier')
        self.write('third_party/excluded/LICENSE', b'excluded dependency')
        package_build.copy_package_licenses('package', [str(source)])
        copied = {
            path.relative_to('package').as_posix(): path.read_bytes()
            for path in Path('package').rglob('*')
            if path.is_file()
        }
        expected = {'LICENSE': self.project_license}
        expected.update({'third_party/included/' + name: data for name, data in notices.items()})
        self.assertEqual(copied, expected)
        self.assertFalse(Path('package/third_party/excluded').exists())

    def test_absolute_inputs_preserve_complete_statement_bytes(self):
        source = self.write('third_party/included/value.cpp', b'source')
        statement = b'Original copyright\r\nFull grant\r\nRestriction\r\nDisclaimer\r\n'
        notice = self.write('third_party/included/LICENSE_1_0.txt', statement)
        package_build.copy_package_licenses('package', [str(source.resolve())])
        destination = Path('package/third_party/included/LICENSE_1_0.txt')
        self.assertEqual(destination.read_bytes(), statement)
        self.assertEqual(notice.read_bytes(), statement)
        self.assertEqual(Path('package/LICENSE').read_bytes(), self.project_license)
        self.assertEqual(Path('LICENSE').read_bytes(), self.project_license)


if __name__ == '__main__':
    unittest.main()
