"""Exercise the qualifier's source extraction with a real incremental wheel build."""
import importlib.util
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tomllib
import tarfile
from compression import zstd

import pytest


@pytest.mark.parametrize("option,diagnostic", [
    ("--native-build-dir", "build directories must be inside workspace-build-directory"),
    ("--wheel-build-dir", "build directories must be inside workspace-build-directory"),
    ("--arrow-prefix", "Arrow reference SDK is missing ArrowConfig.cmake"),
    ("--python", "Python interpreter is not executable"),
])
def test_qualification_rejects_invalid_external_paths_before_building(tmp_path, option, diagnostic):
    root = Path(__file__).resolve().parents[2]
    command = ["uv", "run", "--no-project", "--python", sys.executable, "python",
               root / "scripts/qualify_install.py", option, tmp_path / "missing",
               "--work-dir", tmp_path / "output"]
    result = subprocess.run(command, cwd=tmp_path, capture_output=True, text=True, timeout=30)
    assert result.returncode == 2, result.stdout + result.stderr
    assert diagnostic in result.stderr
    assert not (tmp_path / "output").exists()


def test_native_capsule_retires_only_ordinary_passing_images(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[2]
    monkeypatch.syspath_prepend(str(root / 'scripts'))
    spec = importlib.util.spec_from_file_location('qualify_install', root / 'scripts/qualify_install.py')
    qualifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(qualifier)
    source = tmp_path / 'source'
    source.mkdir()
    program = source / 'pass.py'
    program.write_text(f'#!/usr/bin/env -S uv run --no-project --python {sys.executable} python\n'
                       'print("passed")\n')
    program.chmod(0o755)
    (source / 'CMakeLists.txt').write_text(f'''
cmake_minimum_required(VERSION 3.28)
project(capsule NONE)
enable_testing()
file(MAKE_DIRECTORY "${{CMAKE_BINARY_DIR}}/tests/consumer")
foreach(name ordinary calibration control)
  configure_file("{program}" "${{CMAKE_BINARY_DIR}}/${{name}}" COPYONLY)
  add_test(NAME ${{name}} COMMAND "${{CMAKE_BINARY_DIR}}/${{name}}")
endforeach()
configure_file("{program}" "${{CMAKE_BINARY_DIR}}/tests/consumer/query_consumer" COPYONLY)
add_test(NAME sdk COMMAND "${{CMAKE_BINARY_DIR}}/tests/consumer/query_consumer")
''')
    build = tmp_path / 'build'
    subprocess.run(['cmake', '-S', source, '-B', build], check=True)
    subprocess.run(['ctest', '--test-dir', build, '--output-on-failure'], check=True)
    fixture = build / ('fixture.dylib' if sys.platform == 'darwin' else 'fixture.so')
    fixture.write_bytes(b'fixture library bytes')
    qualifier.seal_native_tests(build, tmp_path / 'native')
    with zstd.open(tmp_path / 'native.tar.zst', 'rb') as stream:
        with tarfile.open(fileobj=stream, mode='r|') as archive:
            actual = {member.name: archive.extractfile(member).read() for member in archive}
    assert set(actual) == {'calibration', 'control', 'tests/consumer/query_consumer', fixture.name}
    assert actual['calibration'] == program.read_bytes()
    assert actual[fixture.name] == b'fixture library bytes'
    record = json.loads((tmp_path / 'native.json').read_text())
    assert record['retired_images'] == {
        'ordinary': {'sha256': hashlib.sha256(program.read_bytes()).hexdigest(),
                     'size': program.stat().st_size}}
    assert (build / 'ordinary').is_file()
    qualifier.seal_native_tests(build, tmp_path / 'sdk', retain_executables=True)
    sdk = json.loads((tmp_path / 'sdk.json').read_text())
    assert set(sdk['members']) == set(actual) | {'ordinary'}
    assert sdk['retired_images'] == {}


def test_sdk_inventory_records_installed_library_and_header_before_relocation(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[2]
    monkeypatch.syspath_prepend(str(root / 'scripts'))
    import qualify_install
    source = tmp_path / 'source'
    source.mkdir()
    (source / 'sdk.cc').write_text('int sdk_value() { return 7; }\n')
    (source / 'sdk.h').write_bytes(b'int sdk_value();\n')
    (source / 'CMakeLists.txt').write_text('''
cmake_minimum_required(VERSION 3.28)
project(inventory LANGUAGES CXX)
add_library(sdk STATIC sdk.cc)
install(TARGETS sdk ARCHIVE DESTINATION lib COMPONENT Development)
install(FILES sdk.h DESTINATION include COMPONENT Development)
''')
    build, prefix = tmp_path / 'build', tmp_path / 'installed'
    ccache = shutil.which('ccache') or str(root / 'prefix/ccache/ccache')
    subprocess.run(['cmake', '-S', source, '-B', build, '-G', 'Ninja',
                    f'-DCMAKE_CXX_COMPILER_LAUNCHER={ccache};max_size={qualify_install.CCACHE_MAX_SIZE};compiler_check=content'],
                   check=True)
    subprocess.run(['cmake', '--build', build], check=True)
    subprocess.run(['cmake', '--install', build, '--prefix', prefix,
                    '--component', 'Development'], check=True)
    receipt = tmp_path / 'installed.json'
    qualify_install.write_sdk_inventory(prefix, receipt)
    prefix.rename(tmp_path / 'relocated')
    record = json.loads(receipt.read_text())
    assert record == {'files': {
        'include/sdk.h': hashlib.sha256(b'int sdk_value();\n').hexdigest(),
        'lib/libsdk.a': hashlib.sha256((tmp_path / 'relocated/lib/libsdk.a').read_bytes()).hexdigest(),
    }}
    (tmp_path / 'relocated/include/sdk.h').write_bytes(b'changed header')
    assert json.loads(receipt.read_text()) == record


def test_context_recipe_stages_with_the_standard_python_suite(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[2]
    monkeypatch.syspath_prepend(str(root / 'scripts'))
    spec = importlib.util.spec_from_file_location('qualify_install', root / 'scripts/qualify_install.py')
    qualifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(qualifier)
    recipe = root / 'benchmarks/experiments/context_projection/installed.toml'
    argv = tomllib.loads(recipe.read_text())['check'][0]['argv']
    extra = Path(argv[argv.index('--extra-python-test') + 1].replace('$source', str(root)))
    qualifier.stage_python_tests(root / 'tests/python', tmp_path / 'checks', [extra])


def test_extra_python_checks_run_without_changing_source(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[2]
    monkeypatch.syspath_prepend(str(root / 'scripts'))
    spec = importlib.util.spec_from_file_location('qualify_install', root / 'scripts/qualify_install.py')
    qualifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(qualifier)
    source = tmp_path / 'source'
    source.mkdir()
    results = tmp_path / 'results'
    results.mkdir()
    (source / 'test_core.py').write_text(
        f'def test_core():\n    from pathlib import Path\n'
        f'    Path({str(results / "core")!r}).write_text("passed")\n')
    extra = tmp_path / 'test_experiment.py'
    extra.write_text(
        f'def test_experiment():\n    from pathlib import Path\n'
        f'    Path({str(results / "experiment")!r}).write_text("passed")\n')
    destination = tmp_path / 'checks'
    qualifier.stage_python_tests(source, destination, [extra])
    subprocess.run(qualifier.python_command(sys.executable, '-I', '-m', 'pytest',
                                          destination, '-q'), check=True, cwd=tmp_path)
    assert (results / 'core').read_text() == 'passed'
    assert (results / 'experiment').read_text() == 'passed'
    assert sorted(path.name for path in source.iterdir()) == ['test_core.py']
    collision = tmp_path / 'test_core.py'
    collision.write_text('raise RuntimeError("must not replace the core test")\n')
    with pytest.raises(FileExistsError):
        qualifier.stage_python_tests(source, tmp_path / 'collision', [collision])


def test_reused_wheel_build_installs_changed_native_source(tmp_path, monkeypatch):
    root = Path(__file__).resolve().parents[2]
    monkeypatch.syspath_prepend(str(root / 'scripts'))
    spec = importlib.util.spec_from_file_location('qualify_install', root / 'scripts/qualify_install.py')
    qualifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(qualifier)
    project = tmp_path / 'project'
    project.mkdir()
    (project / 'pyproject.toml').write_text('''
[build-system]
requires = ["scikit-build-core==1.1.1"]
build-backend = "scikit_build_core.build"
[project]
name = "quixote-rebuild-probe"
version = "0.0.0"
[tool.scikit-build]
wheel.packages = []
sdist.inclusion-mode = "explicit"
sdist.include = ["/pyproject.toml", "/CMakeLists.txt", "/probe.cc"]
''')
    (project / 'CMakeLists.txt').write_text('''
cmake_minimum_required(VERSION 3.28)
project(rebuild_probe LANGUAGES CXX)
find_package(Python COMPONENTS Interpreter Development.Module REQUIRED)
Python_add_library(_rebuild_probe MODULE WITH_SOABI probe.cc)
install(TARGETS _rebuild_probe LIBRARY DESTINATION .)
''')
    ccache = shutil.which('ccache') or str(root / 'prefix/ccache/ccache')
    assert Path(ccache).is_file(), 'Native tooling regression requires the configured ccache'
    environment = os.environ.copy()
    # Keep the installed build tools and their shared caches; isolate artifacts.
    environment['CMAKE_BUILD_PARALLEL_LEVEL'] = '2'
    build = tmp_path / 'wheel-build'
    extracted = tmp_path / 'source-archive'
    installed = tmp_path / 'installed'
    subprocess.run(['uv', 'venv', installed, '--python', sys.executable],
                   check=True, env=environment)
    for value in (7, 42):
        (project / 'probe.cc').write_text('''
#include <Python.h>
static PyObject* value(PyObject*, PyObject*) { return PyLong_FromLong(VALUE); }
static PyMethodDef methods[] = {{"value", value, METH_NOARGS, nullptr}, {nullptr}};
static PyModuleDef module = {PyModuleDef_HEAD_INIT, "_rebuild_probe", nullptr, -1, methods};
PyMODINIT_FUNC PyInit__rebuild_probe() { return PyModule_Create(&module); }
'''.replace('VALUE', str(value)))
        dist = tmp_path / f'dist-{value}'
        subprocess.run(['uv', 'build', project, '--sdist', '--no-build-isolation',
                        '--python', sys.executable, '--out-dir', dist],
                       check=True, env=environment)
        if extracted.exists():
            shutil.rmtree(extracted)
        source = qualifier.extract_source(next(dist.glob('*.tar.gz')), extracted)
        subprocess.run(['uv', 'build', source, '--wheel', '--no-build-isolation',
                        '--python', sys.executable, '--out-dir', dist,
                        '-C', f'build-dir={build}', '-C', 'cmake.define.CMAKE_CXX_SCAN_FOR_MODULES=OFF',
                        '-C', f'cmake.define.CMAKE_CXX_COMPILER_LAUNCHER={ccache};max_size=8GiB;compiler_check=content'],
                       check=True, env=environment, cwd=source)
        subprocess.run(['uv', 'pip', 'install', '--python', installed / 'bin/python',
                        '--no-deps', '--reinstall', next(dist.glob('*.whl'))],
                       check=True, env=environment)
        result = subprocess.check_output(
            qualifier.python_command(installed / 'bin/python', '-I', '-c',
                                     'import _rebuild_probe; print(_rebuild_probe.value())'),
            text=True, env=environment, cwd=tmp_path)
        assert int(result) == value
