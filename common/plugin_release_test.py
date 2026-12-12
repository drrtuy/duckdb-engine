from pathlib import Path
import subprocess
import tempfile
import unittest


HELPER = Path(__file__).resolve().parents[1] / 'cmake' / 'duckdb-release.cmake'


class ReleaseTest(unittest.TestCase):
    def configure(self, server_release='1%{?dist}'):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'probe.cc').write_text('int probe() { return 0; }\n')
            (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.12)
project(release_probe LANGUAGES CXX)
add_library(probe STATIC probe.cc)
set_target_properties(probe PROPERTIES COMPILE_DEFINITIONS "PLUGIN_VERSION=\\\"2.0.1\\\";OTHER=1")
set(DUCKDB_PLUGIN_VERSION "2.0.1-2")
set(DUCKDB_PLUGIN_CMAKE_VERSION "2.0.1")
set(SERVER_VERSION "13.2.2")
set(SYSTEM_NAME_AND_PROCESSOR "linux-x86_64")
set(CPACK_PACKAGE_NAME "mariadb-plugin-probe")
set(CPACK_RPM_PACKAGE_RELEASE "''' + server_release + '''")
set(CPACK_RPM_PACKAGE_REQUIRES "MariaDB-server = 13.2.2-%{release}")
set(ARG_COMPONENT "probe")
set(CPACK_RPM_probe_PACKAGE_REQUIRES "${CPACK_RPM_PACKAGE_REQUIRES}")
set(DEB ON)
macro(SET_PLUGIN_DEB_VERSION plugin version)
  set(CPACK_DEBIAN_PACKAGE_VERSION "1:${version}+maria~test")
endmacro()
include("''' + HELPER.as_posix() + '''")
duckdb_apply_release_version(probe)
get_target_property(definitions probe COMPILE_DEFINITIONS)
foreach(variable definitions CPACK_DEBIAN_PACKAGE_VERSION CPACK_RPM_PACKAGE_VERSION
    CPACK_RPM_PACKAGE_RELEASE CPACK_RPM_PACKAGE_REQUIRES CPACK_RPM_probe_PACKAGE_REQUIRES
    CPACK_PACKAGE_FILE_NAME CPACK_PACKAGE_VERSION)
  message(STATUS "CHECK_${variable}=${${variable}}")
endforeach()
''')
            result = subprocess.run(['cmake', '-S', str(root), '-B', str(root / 'build')],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return dict(line.removeprefix('-- CHECK_').split('=', 1)
                        for line in result.stdout.splitlines() if line.startswith('-- CHECK_'))

    def test_full_release_metadata(self):
        values = self.configure()
        self.assertEqual(values['definitions'], 'OTHER=1;PLUGIN_VERSION="2.0.1-2"')
        self.assertEqual(values['CPACK_DEBIAN_PACKAGE_VERSION'], '1:13.2.2-2.0.1-2+maria~test')
        self.assertEqual(values['CPACK_RPM_PACKAGE_VERSION'], '13.2.2_2.0.1')
        self.assertEqual(values['CPACK_RPM_PACKAGE_RELEASE'], '2%{?dist}')
        self.assertEqual(values['CPACK_PACKAGE_VERSION'], '2.0.1-2')
        self.assertEqual(values['CPACK_PACKAGE_FILE_NAME'], 'mariadb-plugin-probe-13.2.2-2.0.1-2-linux-x86_64')

    def test_server_release_is_not_plugin_release(self):
        for release in ('1%{?dist}', '4%{?dist}'):
            with self.subTest(server_release=release):
                values = self.configure(release)
                expected = 'MariaDB-server = 13.2.2-' + release
                self.assertEqual(values['CPACK_RPM_PACKAGE_REQUIRES'], expected)
                self.assertEqual(values['CPACK_RPM_probe_PACKAGE_REQUIRES'], expected)


if __name__ == '__main__':
    unittest.main()
