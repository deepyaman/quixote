"""Replay exported native CPU samples without losing unknown stack coverage."""
import json
from pathlib import Path
import subprocess
import sys

import pytest


SCRIPT = Path(__file__).resolve().parents[2] / "scripts/cpu_profile.py"


@pytest.fixture
def recording(tmp_path):
    (tmp_path / "toc.xml").write_text(
        '<trace-toc><run><info><target><process pid="42" return-exit-status="0"/>'
        '</target></info></run></trace-toc>')
    (tmp_path / "time-profile.xml").write_text('''<trace-query-result><node>
      <schema name="time-profile">
        <col><mnemonic>process</mnemonic></col><col><mnemonic>thread-state</mnemonic></col>
        <col><mnemonic>weight</mnemonic></col><col><mnemonic>core</mnemonic></col>
        <col><mnemonic>stack</mnemonic></col>
      </schema>
      <row><process id="p"><pid>42</pid></process><thread-state id="r">Running</thread-state>
        <weight>2000000</weight><core id="c" fmt="CPU 1 (P Core)"/>
        <tagged-backtrace><backtrace>
          <frame name="Decode" addr="0x1010"><binary id="a" name="query_probe" UUID="A" load-addr="0x1000"/></frame>
          <frame id="root" name="Root" addr="0x1020"><binary ref="a"/></frame>
          <frame ref="root"/>
        </backtrace></tagged-backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>3000000</weight><core ref="c"/>
        <backtrace><frame name="Decode" addr="0x1014"><binary ref="a"/></frame>
          <frame ref="root"/></backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>4000000</weight><core ref="c"/>
        <tagged-backtrace><backtrace id="btrace">
          <frame name="Decode" addr="0x2010"><binary name="codec" UUID="B" load-addr="0x2000"/></frame>
          <frame ref="root"/>
        </backtrace></tagged-backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>1000000</weight><core ref="c"/>
        <tagged-backtrace><backtrace ref="btrace"/></tagged-backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>1000000</weight><core ref="c"/>
        <backtrace><frame addr="0x9999"/></backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>2000000</weight><core ref="c"/>
        <sentinel/></row>
      <row><process><pid>43</pid></process><thread-state ref="r"/><weight>999000000</weight><core ref="c"/>
        <backtrace><frame ref="root"/></backtrace></row>
      <row><process ref="p"/><thread-state>Blocked</thread-state><weight>999000000</weight><core ref="c"/>
        <backtrace><frame ref="root"/></backtrace></row>
    </node></trace-query-result>''')
    return tmp_path


def run_profile(directory, *extra):
    return subprocess.run(
        ["uv", "run", "--no-project", "--python", sys.executable, "python",
         str(SCRIPT), str(directory / "toc.xml"), str(directory / "time-profile.xml"), *extra],
        capture_output=True, text=True, timeout=20)


def test_cpu_samples_keep_process_image_and_unknown_coverage(recording):
    result = run_profile(recording)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["pid"] == 42
    assert report["scope"] == "whole_process"
    assert report["sample_count"] == 6
    assert report["sampled_running_ms"] == 13
    assert report["missing_stack_ms"] == 2
    assert report["unsymbolized_leaf_ms"] == 1
    assert report["core_sampled_ms"] == {"CPU 1 (P Core)": 13}
    assert [(row["image_uuid"], row["function"], row["sampled_ms"])
            for row in report["self"]] == [("A", "Decode", 5), ("B", "Decode", 5),
                                          (None, "0x9999", 1)]
    # Recursive frames count once per sample; inclusive totals may overlap.
    root = next(row for row in report["inclusive"] if row["function"] == "Root")
    assert root["sampled_ms"] == 10
    assert report["images"] == [
        {"uuid": "A", "name": "query_probe", "load_address": "0x1000", "path": None},
        {"uuid": "B", "name": "codec", "load_address": "0x2000", "path": None}]


def test_leaf_samples_keep_nearest_caller_and_distinct_return_addresses(recording):
    path = recording / "time-profile.xml"
    text = path.read_text().replace(
        '<frame name="Decode" addr="0x2010"><binary name="codec" UUID="B" load-addr="0x2000"/></frame>',
        '<frame name="Decode" addr="0x2010"><binary name="codec" UUID="B" load-addr="0x2000"/></frame>'
        '<frame name="Invocation" addr="0x1030"><binary ref="a"/></frame>')
    text = text.replace('</node>', '''
      <row><process ref="p"/><thread-state ref="r"/><weight>3000000</weight>
        <core fmt="CPU 6 (E Core)"/>
        <backtrace><frame name="Decode"><binary name="codec" UUID="B" load-addr="0x2000"/></frame>
          <frame name="Invocation" addr="0x1040"><binary ref="a"/></frame>
          <frame ref="root"/></backtrace></row>
    </node>''')
    path.write_text(text)
    result = run_profile(recording, '--caller-image', 'A')
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report['caller_sampled_ms'] == 13
    assert report['unattributed_caller_ms'] == 3
    sites = {(r['leaf']['image_uuid'], r['caller']['function'], r['caller']['offset']): r
             for r in report['caller_sites']}
    assert {k: r['sampled_ms'] for k, r in sites.items()} == {
        ('A', 'Root', 32): 5, ('B', 'Invocation', 48): 5, ('B', 'Invocation', 64): 3}
    assert sites['B', 'Invocation', 64]['core_sampled_ms'] == {'CPU 6 (E Core)': 3}
    assert sites['B', 'Invocation', 48]['caller']['address'] == '0x1030'
    assert sites['B', 'Invocation', 48]['caller']['load_address'] == '0x1000'


def test_leaf_instruction_sites_keep_offsets_images_and_missing_addresses(recording):
    path = recording / 'time-profile.xml'
    path.write_text(path.read_text().replace('</node>', '''
      <row><process ref="p"/><thread-state ref="r"/><weight>4000000</weight>
        <core fmt="CPU 6 (E Core)"/>
        <backtrace><frame name="Decode"><binary ref="a"/></frame></backtrace></row>
    </node>'''))
    result = run_profile(recording)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    sites = {(r['image_uuid'], r['function'], r['offset']): r for r in report['leaf_sites']}
    assert {k: r['sampled_ms'] for k, r in sites.items()} == {
        ('A', 'Decode', 16): 2, ('A', 'Decode', 20): 3,
        ('B', 'Decode', 16): 5, ('A', 'Decode', None): 4, (None, '0x9999', None): 1}
    assert sites['A', 'Decode', 20]['address'] == '0x1014'
    assert sites['A', 'Decode', 20]['load_address'] == '0x1000'
    assert sites['A', 'Decode', None]['address'] is None
    assert sites['A', 'Decode', None]['core_sampled_ms'] == {'CPU 6 (E Core)': 4}
    assert sum(r['sampled_ms'] for r in sites.values()) == 15
    assert report['sampled_running_ms'] == 17 and report['missing_stack_ms'] == 2


def test_missing_caller_address_stays_unknown(recording):
    path = recording / 'time-profile.xml'
    path.write_text(path.read_text().replace('name="Root" addr="0x1020"', 'name="Root"'))
    result = run_profile(recording, '--caller-image', 'A')
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report['caller_sampled_ms'] == 10
    assert report['unattributed_caller_ms'] == 3
    assert all(r['caller']['offset'] is None and r['caller']['address'] is None
               for r in report['caller_sites'])


def test_instruction_sites_preserve_locations_beyond_the_ranked_summary(recording):
    path = recording / 'time-profile.xml'
    rows = ''.join(f'''<row><process ref="p"/><thread-state ref="r"/><weight>1000000</weight>
      <core ref="c"/><backtrace><frame name="Loop" addr="{0x1100 + 4 * i:#x}">
      <binary ref="a"/></frame></backtrace></row>''' for i in range(55))
    path.write_text(path.read_text().replace('</node>', rows + '</node>'))
    result = run_profile(recording)
    assert result.returncode == 0, result.stderr
    sites = [r for r in json.loads(result.stdout)['leaf_sites'] if r['function'] == 'Loop']
    assert len(sites) == 55 and sum(r['sampled_ms'] for r in sites) == 55
    assert {r['offset'] for r in sites} >= {256, 472}


def test_function_samples_are_attributed_to_their_recorded_cores(recording):
    path = recording / "time-profile.xml"
    path.write_text(path.read_text().replace("</node>", '''
      <row><process ref="p"/><thread-state ref="r"/><weight>5000000</weight>
        <core id="e" fmt="CPU 6 (E Core)"/>
        <backtrace><frame name="Decode"><binary ref="a"/></frame>
          <frame ref="root"/><frame ref="root"/></backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>3000000</weight><core ref="e"/>
        <backtrace ref="btrace"/></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>2000000</weight><core/>
        <backtrace><frame addr="0x8888"/></backtrace></row>
      <row><process ref="p"/><thread-state ref="r"/><weight>7000000</weight><core ref="e"/>
        <sentinel/></row>
    </node>'''))
    result = run_profile(recording)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["sampled_running_ms"] == 30
    assert report["core_sampled_ms"] == {
        "CPU 1 (P Core)": 13, "CPU 6 (E Core)": 15, "<unknown>": 2}
    own = {(row["image_uuid"], row["function"]): row for row in report["self"]}
    assert own["A", "Decode"]["core_sampled_ms"] == {
        "CPU 1 (P Core)": 5, "CPU 6 (E Core)": 5}
    assert own["B", "Decode"]["core_sampled_ms"] == {
        "CPU 1 (P Core)": 5, "CPU 6 (E Core)": 3}
    assert own[None, "0x8888"]["core_sampled_ms"] == {"<unknown>": 2}
    root = next(row for row in report["inclusive"] if row["function"] == "Root")
    assert root["sampled_ms"] == 18
    assert root["core_sampled_ms"] == {"CPU 1 (P Core)": 10, "CPU 6 (E Core)": 8}
    assert report["missing_stack_core_ms"] == {"CPU 1 (P Core)": 2, "CPU 6 (E Core)": 7}
    assert report["unsymbolized_leaf_core_ms"] == {"CPU 1 (P Core)": 1, "<unknown>": 2}


@pytest.mark.parametrize(("filename", "old", "new", "error"), [
    ("toc.xml", 'return-exit-status="0"', 'return-exit-status="1"', "successfully completed target"),
    ("toc.xml", 'pid="42"', 'pid="44"', "no running samples"),
    ("time-profile.xml", 'ref="root"', 'ref="absent"', "missing XML reference"),
    ("time-profile.xml", '<weight>2000000</weight>', '<weight>-1</weight>', "positive sample weight"),
])
def test_invalid_cpu_recording_is_not_reported_as_complete(recording, filename, old, new, error):
    path = recording / filename
    path.write_text(path.read_text().replace(old, new))
    result = run_profile(recording)
    assert result.returncode != 0 and error in result.stderr


def test_direct_tagged_frames_from_time_profiler(recording):
    path = recording / "time-profile.xml"
    path.write_text(path.read_text().replace("</node>", """
      <row><process ref="p"/><thread-state ref="r"/><weight>4000000</weight><core ref="c"/>
        <tagged-backtrace><frame ref="root"/></tagged-backtrace></row>
    </node>"""))
    result = run_profile(recording)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["sampled_running_ms"] == 17
    root = next(item for item in report["self"] if item["function"] == "Root")
    assert root["sampled_ms"] == 4
