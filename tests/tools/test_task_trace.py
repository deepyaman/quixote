"""Trace replay must preserve ownership and distinguish dispatch from settlement."""
import json
from pathlib import Path
import subprocess
import sys

import pytest


ANALYZER = Path(__file__).resolve().parents[2] / "scripts/task_trace.py"


@pytest.fixture
def capture(tmp_path):
    path = tmp_path / "tasks.csv"
    # Nanoseconds. The address 99 is deliberately reused by the second query.
    path.write_text(json.dumps({"format": "quixote-task-trace-v3", "detail": "tasks", "pid": 1,
                                "thread_cpu_resolution_ns": 1, "clock_error": False,
                                "dropped": 0, "events": 28}) + "\n" +
                    "ns,tid,event,object,task,value\n" +
                    "1000,1,caller_begin,1,0,1\n"
                    "2000,1,query_create,99,1,0\n"
                    "3000,1,query_queue,99,0,0\n"
                    "5000,1,query_admit,99,0,0\n"
                    "6000,1,context_ready,99,0,1\n"
                    "9000,1,task_submit,99,10,1\n"
                    "10000,1,wait_begin,99,0,0\n"
                    "11000,2,worker_begin,99,10,1\n"
                    "12000,2,runtime_begin,99,10,1\n"
                    "13000,2,entry_ready,99,10,1\n"
                    "14000,2,invoke_begin,99,10,1\n"
                    "17000,2,invoke_end,99,10,1\n"
                    "18000,2,complete_begin,99,10,1\n"
                    "19000,2,complete_locked,99,10,1\n"
                    "20000,2,complete_unlocked,99,10,1\n"
                    "21000,2,query_done,99,0,0\n"
                    "22000,2,runtime_end,99,10,1\n"
                    "23000,2,body_end,99,10,1\n"
                    "24000,2,captures_released,99,10,1\n"
                    "26000,1,wait_ready,99,0,0\n"
                    "27000,1,wait_return,99,0,0\n"
                    "28000,1,caller_cpu,1,0,6000\n"
                    "28000,1,caller_end,1,0,1\n"
                    "29000,1,caller_begin,2,0,0\n"
                    "30000,1,query_create,99,2,0\n"
                    "31000,1,query_done,99,0,0\n"
                    "32000,1,caller_cpu,2,0,1000\n"
                    "32000,1,caller_end,2,0,0\n"
                    "33000,2,worker_cpu,99,10,12000\n"
                    "33000,2,worker_end,99,10,1\n")
    return path


def analyze(path, *args):
    return subprocess.run(["uv", "run", "--no-project", "--python", sys.executable,
                           "python", str(ANALYZER), str(path), *map(str, args)],
                          capture_output=True, text=True, timeout=30)


def test_zstd_scopes_isolate_only_final_invocation_work_after_request(cancellation_capture):
    path, receipt, _ = cancellation_capture
    lines = path.read_text().splitlines()
    metadata = json.loads(lines[0])
    metadata['zstd_scopes'] = True
    body = lines[2:] + ['14200,2,zstd_begin,99,10,1', '15400,2,zstd_end,99,10,1',
                       '15600,2,zstd_begin,99,10,1', '16100,2,zstd_end,99,10,1']
    metadata['events'] = len(body)
    path.write_text(json.dumps(metadata) + '\n' + lines[1] + '\n' +
                    '\n'.join(sorted(body, key=lambda row: int(row.split(',')[0]))) + '\n')
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    report = json.loads(run.stdout)
    scopes = report['zstd_scopes']
    assert [row['scope_us'] for row in scopes] == [1.2, .5]
    sample = report['cancellation']['samples'][0]
    assert sample['zstd_at_request'] == 1
    assert sample['last_zstd_end_us'] == 1.1
    assert sample['last_invoke_zstd_after_request_us'] == .9
    assert sample['last_invoke_end_us'] == 2


@pytest.mark.parametrize('events,declared', [
    (['14500,2,zstd_begin,99,10,1'], True),
    (['14500,2,zstd_end,99,10,1'], True),
    (['14500,2,zstd_begin,99,10,1', '15000,2,zstd_begin,99,10,1',
      '16000,2,zstd_end,99,10,1'], True),
    (['13500,2,zstd_begin,99,10,1', '15000,2,zstd_end,99,10,1'], True),
    (['14500,2,zstd_begin,99,10,1', '17500,2,zstd_end,99,10,1'], True),
    (['14500,2,zstd_begin,99,10,1', '15000,2,zstd_end,99,10,1'], False),
])
def test_invalid_zstd_scopes_rejected(capture, events, declared):
    lines = capture.read_text().splitlines()
    metadata = json.loads(lines[0])
    if declared:
        metadata['zstd_scopes'] = True
    body = lines[2:] + events
    metadata['events'] = len(body)
    capture.write_text(json.dumps(metadata) + '\n' + lines[1] + '\n' +
                       '\n'.join(sorted(body, key=lambda row: int(row.split(',')[0]))) + '\n')
    run = analyze(capture)
    assert run.returncode != 0
    assert 'Zstd scope' in run.stderr


@pytest.fixture
def cancellation_capture(capture, tmp_path):
    text = capture.read_text().replace('"events": 28', '"events": 30')
    text = text.replace('1000,1,caller_begin,1,0,1', '1000,1,caller_begin,1,0,0')
    text = text.replace('28000,1,caller_end,1,0,1', '28000,1,caller_end,1,0,0')
    # The second query reuses the address but is an unscoped retry.
    text = text.replace('30000,1,query_create,99,2,0', '30000,1,query_create,99,0,0')
    capture.write_text(text)
    sample = dict(index=0, issue_ns=1000, scheduled_ns=15000,
                  request_begin_ns=15000, request_return_ns=16000,
                  observed_ns=27000, released_ns=34000, outcome='cancelled')
    result = dict(short_samples=[], cancel_samples=[sample], attempted_queries=1,
                  cancelled_queries=1, completed_queries=0)
    receipt = tmp_path / 'receipt.json'
    receipt.write_text(json.dumps(dict(pid=1, returncode=0, stderr='', stdout=json.dumps(result))))
    return capture, receipt, result


def test_cancellation_separates_request_query_drain_and_physical_settlement(cancellation_capture):
    path, receipt, _ = cancellation_capture
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    report = json.loads(run.stdout)
    assert 'cancellation' in report, report.keys()
    sample = report['cancellation']['samples'][0]
    assert sample['query_id'] == 1 and sample['admitted_at_request'] is True
    assert sample['pending_at_request'] == sample['cpu_at_request'] == 1
    assert sample['io_at_request'] == sample['initializing_cpu_at_request'] == 0
    assert sample['after_initialization_cpu_at_request'] == 1
    assert sample['request_us'] == 1 and sample['observed_us'] == 12
    assert sample['query_drain_us'] == 6 and sample['worker_drain_us'] == 18
    assert sample['last_invoke_end_us'] == 2 and sample['post_invoke_drain_us'] == 4
    assert sample['worker_tail_us'] == 6 and sample['released_us'] == 19
    assert report['cancellation']['cancelled_us']['worker_drain_us']['p99'] == 18
    assert report['cancellation']['cancelled_us']['query_drain_us']['median'] == 6
    assert report['cancellation']['cancelled_us']['post_invoke_drain_us']['p99'] == 4


def test_cancellation_uses_the_final_invocation_across_workers(cancellation_capture):
    path, receipt, _ = cancellation_capture
    lines = path.read_text().splitlines()
    metadata = json.loads(lines[0])
    extra = [
        '6000,1,context_ready,99,0,3', '9000,1,task_submit,99,11,3',
        '11000,3,worker_begin,99,11,3', '12000,3,runtime_begin,99,11,3',
        '13000,3,entry_ready,99,11,3', '15000,3,invoke_begin,99,11,3',
        '20000,3,invoke_end,99,11,3', '20500,3,complete_begin,99,11,3',
        '20700,3,complete_locked,99,11,3', '20900,3,complete_unlocked,99,11,3',
        '22000,3,runtime_end,99,11,3', '23000,3,body_end,99,11,3',
        '24000,3,captures_released,99,11,3', '28000,3,worker_cpu,99,11,7000',
        '28000,3,worker_end,99,11,3',
    ]
    metadata['events'] += len(extra)
    rows = sorted(lines[2:] + extra, key=lambda line: int(line.split(',')[0]))
    path.write_text('\n'.join([json.dumps(metadata), lines[1], *rows]) + '\n')
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    sample = json.loads(run.stdout)['cancellation']['samples'][0]
    assert sample['last_invoke_end_us'] == 5 and sample['post_invoke_drain_us'] == 1


def test_cancellation_before_any_invocation_is_all_drain(cancellation_capture):
    path, receipt, _ = cancellation_capture
    text = path.read_text().replace('"events": 30', '"events": 28')
    text = text.replace('14000,2,invoke_begin,99,10,1\n', '')
    text = text.replace('17000,2,invoke_end,99,10,1\n', '')
    path.write_text(text)
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    sample = json.loads(run.stdout)['cancellation']['samples'][0]
    assert sample['last_invoke_end_us'] == 0 and sample['post_invoke_drain_us'] == 6


def test_cancellation_after_invocation_keeps_only_remaining_drain(cancellation_capture):
    path, receipt, result = cancellation_capture
    result['cancel_samples'][0].update(request_begin_ns=20000, request_return_ns=20500)
    receipt.write_text(json.dumps(dict(pid=1, returncode=0, stderr='', stdout=json.dumps(result))))
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    sample = json.loads(run.stdout)['cancellation']['samples'][0]
    assert sample['last_invoke_end_us'] == 0 and sample['post_invoke_drain_us'] == 1


def test_cancellation_rejects_completion_before_final_invocation(cancellation_capture):
    path, receipt, _ = cancellation_capture
    lines = path.read_text().replace('17000,2,invoke_end', '21500,2,invoke_end').splitlines()
    path.write_text('\n'.join([*lines[:2], *sorted(lines[2:], key=lambda line: int(line.split(',')[0]))]) + '\n')
    run = analyze(path, '--receipt', receipt)
    assert run.returncode != 0
    assert 'completion precedes final invocation' in run.stderr


def test_completion_before_cancel_is_kept_as_a_missed_request(cancellation_capture):
    path, receipt, result = cancellation_capture
    path.write_text(path.read_text().replace('"events": 30', '"events": 31').replace(
        '17000,2,invoke_end', '16000,2,output_publish,99,0,0\n17000,2,invoke_end'))
    result['cancel_samples'][0].update(request_begin_ns=35000, request_return_ns=36000,
                                      released_ns=37000, outcome='completed')
    result.update(cancelled_queries=0, completed_queries=1)
    receipt.write_text(json.dumps(dict(pid=1, returncode=0, stderr='', stdout=json.dumps(result))))
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    report = json.loads(run.stdout)
    assert 'cancellation' in report, report.keys()
    sample = report['cancellation']['samples'][0]
    assert sample['outcome'] == 'completed' and sample['admitted_at_request'] is False
    assert sample['published_at_request'] is True
    assert sample['pending_at_request'] == sample['cpu_at_request'] == 0
    assert sample['query_drain_us'] == sample['worker_drain_us'] == sample['observed_us'] == 0
    assert sample['last_invoke_end_us'] == sample['post_invoke_drain_us'] == 0
    assert report['cancellation']['cancelled'] == 0 and report['cancellation']['completed'] == 1


def test_query_only_cancellation_does_not_invent_worker_drain(cancellation_capture):
    path, receipt, _ = cancellation_capture
    lines = path.read_text().splitlines()
    metadata = json.loads(lines[0])
    rows = [line for line in lines[2:] if line.split(',')[2] != 'context_ready' and
            (line.split(',')[4] == '0' or line.split(',')[2] == 'query_create')]
    metadata.update(detail='queries', events=len(rows))
    path.write_text(json.dumps(metadata) + '\n' + lines[1] + '\n' + '\n'.join(rows) + '\n')
    run = analyze(path, '--receipt', receipt)
    assert run.returncode == 0, run.stderr
    report = json.loads(run.stdout)
    assert 'cancellation' in report, report.keys()
    sample = report['cancellation']['samples'][0]
    assert sample['admitted_at_request'] is True and sample['query_drain_us'] == 6
    assert sample['pending_at_request'] is sample['cpu_at_request'] is None
    assert sample['worker_drain_us'] is sample['worker_tail_us'] is None
    assert sample['last_invoke_end_us'] is sample['post_invoke_drain_us'] is None
    assert report['cancellation']['cancelled_us']['post_invoke_drain_us'] is None
    assert report['cancellation']['cancelled_us']['worker_drain_us'] is None


@pytest.mark.parametrize('damage', [
    lambda r: r['cancel_samples'][0].update(index=9),
    lambda r: r['cancel_samples'][0].update(request_return_ns=14000),
    lambda r: r['cancel_samples'][0].update(observed_ns=20000),
    lambda r: r['cancel_samples'][0].update(released_ns=26000),
    lambda r: r['cancel_samples'][0].update(outcome='failed'),
    lambda r: r.update(attempted_queries=2),
])
def test_invalid_cancellation_attribution_is_rejected(cancellation_capture, damage):
    path, receipt, result = cancellation_capture
    damage(result)
    receipt.write_text(json.dumps(dict(pid=1, returncode=0, stderr='', stdout=json.dumps(result))))
    run = analyze(path, '--receipt', receipt)
    assert run.returncode != 0 and not run.stdout
    assert 'cancellation' in run.stderr.lower(), run.stderr


@pytest.fixture
def query_capture(tmp_path):
    capture = tmp_path / "query.csv"
    rows = '''1000,1,caller_begin,1,0,1
2000,1,query_create,99,1,0
3000,1,query_queue,99,0,0
5000,1,query_admit,99,0,0
6000,2,output_publish,99,0,0
7000,1,output_wait_begin,99,0,0
8000,1,output_wait_ready,99,0,0
8100,1,output_export_begin,99,0,0
9100,1,output_export_locked,99,0,0
11100,1,output_export_end,99,0,0
12000,1,output_handoff,99,0,0
13000,2,query_done,99,0,0
14000,1,wait_begin,99,0,0
15000,1,wait_ready,99,0,0
16000,1,wait_return,99,0,0
17000,1,caller_cpu,1,0,4000
17000,1,caller_end,1,0,1
'''
    metadata = {"format": "quixote-task-trace-v3", "detail": "queries", "pid": 1,
                "thread_cpu_resolution_ns": 1, "clock_error": False,
                "dropped": 0, "events": 17}
    capture.write_text(json.dumps(metadata) + "\nns,tid,event,object,task,value\n" + rows)
    return capture


def test_query_only_capture_reports_phases_without_inventing_task_costs(query_capture):
    result = analyze(query_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["tasks"] is None and report["task_us"] is None
    assert report["short_task_counts"] is None
    assert report["context_workers"] is None
    short = report["short_queries"][0]
    assert "worker_cpu_us" not in short and "cpu_tasks" not in short
    assert short["admission_us"] == 2
    assert short["output_handoff_us"] == 4
    assert short["output_export_wait_us"] == 1
    assert short["output_export_locked_us"] == 2
    assert short["caller_cpu_us"] == 4 and short["caller_non_cpu_us"] == 12
    phase = report["query_phases"][0]
    assert phase["short"] is True and phase["query_id"] == 1
    assert phase["events"]["output_export_locked"] == 9100
    assert report["query_us"]["short"]["output_export_locked_us"]["median"] == 2
    assert report["query_us"]["short"]["caller_to_create_us"]["median"] == 1
    assert report["query_us"]["long"]["output_export_locked_us"]["count"] == 0


def test_query_actors_stay_with_generation_when_address_is_reused(query_capture):
    lines = query_capture.read_text().splitlines()
    metadata = json.loads(lines[0])
    rows = lines[2:] + '''18000,3,caller_begin,2,0,3
19000,3,query_create,99,2,0
20000,3,query_queue,99,0,0
21000,3,query_admit,99,0,0
22000,4,output_publish,99,0,0
23000,3,output_wait_begin,99,0,0
24000,3,output_wait_ready,99,0,0
25000,3,output_handoff,99,0,0
26000,3,query_done,99,0,0
27000,3,wait_begin,99,0,0
28000,3,wait_ready,99,0,0
29000,3,wait_return,99,0,0
30000,3,caller_cpu,2,0,3000
30000,3,caller_end,2,0,1'''.splitlines()
    metadata['events'] = len(rows)
    query_capture.write_text('\n'.join([json.dumps(metadata), lines[1], *rows]) + '\n')
    result = analyze(query_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert [(row['query_id'], row['query_create_thread_id'], row['query_done_thread_id'])
            for row in report['query_phases']] == [(1, 1, 2), (2, 3, 3)]
    assert [(row['caller_thread_id'], row['query_done_thread_id'])
            for row in report['short_queries']] == [(1, 2), (3, 3)]


@pytest.fixture
def context_capture(tmp_path):
    rows = []
    for caller, begin, done, short, tasks in [
        (1, 2000, 134000, 0, [(5000, 2, 10, 1, True),
                             (20000, 3, 11, 1, True),
                             (40000, 7, 12, 0, True),
                             (60000, 4, 13, 3, True),
                             (80000, 7, 14, 1, True),
                             (100000, 2, 16, 1, True),
                             (120000, 8, 15, 1, False)]),
        (2, 137000, 174000, 1, [(141000, 5, 20, 1, True),
                               (161000, 5, 21, 1, True)]),
    ]:
        rows += [(begin - 1000, 1, "caller_begin", caller, 0, short),
                 (begin, 1, "query_create", 99, caller, 0),
                 (begin + 1000, 1, "query_queue", 99, 0, 0),
                 (begin + 2000, 1, "query_admit", 99, 0, 0)]
        for base, tid, task, context, invoked in tasks:
            rows += [(base - 1000, 1, "context_ready", 99, 0, context),
                     (base, 1, "task_submit", 99, task, context)]
            entry_ev = "entry_ready" if (context & 1) else "entry_locked"
            for offset, event in [(1000, "worker_begin"), (2000, "runtime_begin"),
                                  (3000, entry_ev), (4000, "invoke_begin"),
                                  (5000, "invoke_end"), (6000, "complete_begin"),
                                  (7000, "complete_locked"), (8000, "complete_unlocked"),
                                  (9000, "runtime_end"), (10000, "body_end"),
                                  (11000, "captures_released"), (12000, "worker_end")]:
                if not invoked and event.startswith("invoke_"):
                    continue
                rows.append((base + offset, tid, event, 99, task, context))
            rows.append((base + 12000, tid, "worker_cpu", 99, task, 6000))
        rows += [(done, 1, "query_done", 99, 0, 0),
                 (done + 1000, 1, "caller_cpu", caller, 0, 1000),
                 (done + 1000, 1, "caller_end", caller, 0, short)]
    rows.sort(key=lambda row: row[0])
    metadata = {"format": "quixote-task-trace-v3", "detail": "tasks", "pid": 1,
                "thread_cpu_resolution_ns": 1, "clock_error": False,
                "dropped": 0, "events": len(rows)}
    path = tmp_path / "context.csv"
    path.write_text(json.dumps(metadata) + "\nns,tid,event,object,task,value\n" +
                    "".join(",".join(map(str, row)) + "\n" for row in rows))
    return path


def test_context_worker_counts_preserve_generation_role_and_actual_invocation(context_capture):
    result = analyze(context_capture)
    assert result.returncode == 0, result.stderr
    counts = json.loads(result.stdout)["context_workers"]
    overall = counts["overall"]
    assert {key: overall[key] for key in (
        "cpu_task_entries", "cpu_invocations", "contexts", "resumptions",
        "worker_changes", "same_worker_resumptions", "io_to_cpu",
        "io_to_cpu_same_worker", "io_to_cpu_changed_worker")} == {
        "cpu_task_entries": 8, "cpu_invocations": 7, "contexts": 3, "resumptions": 4,
        "worker_changes": 3, "same_worker_resumptions": 1, "io_to_cpu": 1,
        "io_to_cpu_same_worker": 1, "io_to_cpu_changed_worker": 0}
    assert overall["distinct_workers_per_context"]["max"] == 3
    assert counts["long"]["worker_changes"] == 3
    assert counts["long"]["contexts"] == 2
    assert counts["short"]["contexts"] == 1
    assert counts["short"]["worker_changes"] == 0
    assert counts["short"]["same_worker_resumptions"] == 1
    assert counts["unattributed"]["contexts"] == 0


def test_context_worker_overlap_is_rejected(context_capture):
    header, columns, *rows = context_capture.read_text().splitlines()
    updated = []
    for row in rows:
        parts = row.split(",")
        if parts[4] == "11":
            parts[0] = str(int(parts[0]) - 14500)
        elif parts[0] == "19000" and parts[2] == "context_ready":
            parts[0] = "5250"
        updated.append(",".join(parts))
    updated.sort(key=lambda row: int(row.split(",")[0]))
    context_capture.write_text("\n".join([header, columns, *updated]) + "\n")
    result = analyze(context_capture)
    assert result.returncode != 0
    assert "overlapping CPU context invocations" in result.stderr


def test_context_worker_partial_invocation_is_rejected(context_capture):
    header, columns, *rows = context_capture.read_text().splitlines()
    rows = [row for row in rows if ",invoke_end,99,10," not in row]
    metadata = json.loads(header)
    metadata["events"] = len(rows)
    context_capture.write_text("\n".join([json.dumps(metadata), columns, *rows]) + "\n")
    result = analyze(context_capture)
    assert result.returncode != 0
    assert "incomplete CPU invocation" in result.stderr


def test_read_handoff_reports_simultaneous_and_first_blockers(query_capture):
    lines = query_capture.read_text().splitlines()
    metadata = json.loads(lines[0])
    metadata["events"] += 8
    rows = ["5100,2,read_handoff,99,0,66",
            "5200,2,read_handoff,99,0,268",
            "5300,2,read_handoff,99,0,512",
            "5400,2,read_borrowed,99,0,2",
            "5500,2,read_handoff,99,0,768",
            "5600,2,read_fallback,99,0,3",
            "5700,2,read_handoff_error,99,0,3",
            "5800,2,read_handoff,99,0,8"]
    query_capture.write_text("\n".join([json.dumps(metadata), *lines[1:6], *rows, *lines[6:]]) + "\n")
    result = analyze(query_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    expected = {"attempts": 5, "reserved": 2, "borrowed": 1, "fallback": 1,
                "errors": 1, "running_context": 1,
                "pending_read_only": 1,
                "blocked_by": {"terminal": 0, "not_ready": 1, "cpu_capacity": 1,
                               "pending_read": 2, "query_order": 0, "context_order": 0},
                "first_blocker": {"terminal": 0, "not_ready": 1, "cpu_capacity": 1,
                                  "pending_read": 1, "query_order": 0, "context_order": 0}}
    assert report["read_handoff"] == expected
    assert report["short_queries"][0]["read_handoff"] == expected
    assert report["tasks"] is None and report["task_us"] is None


@pytest.mark.parametrize("value", [-1, 128])
def test_read_handoff_rejects_invalid_flags(query_capture, value):
    lines = query_capture.read_text().splitlines()
    metadata = json.loads(lines[0])
    metadata["events"] += 1
    query_capture.write_text("\n".join([json.dumps(metadata), *lines[1:6],
        f"5100,2,read_handoff,99,0,{value}", *lines[6:]]) + "\n")
    result = analyze(query_capture)
    assert result.returncode != 0
    assert "invalid read handoff flags" in result.stderr


@pytest.mark.parametrize("missing", ["output_export_begin", "output_export_locked", "output_export_end"])
def test_partial_export_scope_is_rejected(query_capture, missing):
    header, columns, *rows = query_capture.read_text().splitlines()
    metadata = json.loads(header)
    rows = [row for row in rows if f",{missing}," not in row]
    metadata["events"] = len(rows)
    query_capture.write_text(json.dumps(metadata) + "\n" + columns + "\n" + "\n".join(rows) + "\n")
    result = analyze(query_capture)
    assert result.returncode != 0 and "incomplete output export" in result.stderr


@pytest.mark.parametrize("detail", ["unknown", "queries"])
def test_capture_detail_must_match_recorded_events(capture, detail):
    header, *rows = capture.read_text().splitlines()
    metadata = json.loads(header)
    metadata.update(detail=detail, events=30)
    capture.write_text(json.dumps(metadata) + "\n" + "\n".join(rows) + "\n")
    result = analyze(capture)
    assert result.returncode != 0 and "detail" in result.stderr


def test_replay_keeps_task_generation_and_full_settlement(capture):
    # There are 30 rows; a bad declared count must never produce a partial report.
    bad_count = analyze(capture)
    assert bad_count.returncode != 0 and "event count" in bad_count.stderr
    capture.write_text(capture.read_text().replace('"events": 28', '"events": 30'))
    result = analyze(capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["queries"] == 2 and report["tasks"] == 1
    short = report["short_queries"][0]
    assert short["create_to_queue_us"] == 1
    assert short["admission_us"] == 2
    assert short["ready_to_submit_us"] == 3
    assert short["submit_to_worker_us"] == 2
    assert short["invoke_us"] == 3
    assert short["runtime_to_settled_us"] == 11
    assert short["done_to_wait_ready_us"] == 5
    assert short["caller_total_us"] == 27
    assert short["caller_cpu_us"] == 6
    assert short["caller_non_cpu_us"] == 21
    assert short["worker_cpu_us"] == 12
    assert short["worker_non_cpu_us"] == 10


@pytest.mark.parametrize("damage,diagnostic", [
    (lambda s: s.replace('"dropped": 0', '"dropped": 1'), "overflow"),
    (lambda s: s.replace("33000,2,worker_end", "33000,2,body_end"), "worker_end"),
    (lambda s: s.replace("11000,2,worker_begin,99,10", "11000,2,worker_begin,98,10"), "ownership"),
    (lambda s: s.replace('"clock_error": false', '"clock_error": true'), "clock"),
    (lambda s: s.replace("33000,2,worker_cpu,99,10,12000", "33000,3,worker_cpu,99,10,12000"), "thread"),
    (lambda s: s.replace("33000,2,worker_cpu,99,10,12000", "33000,2,worker_cpu,99,10,23000"), "CPU"),
    (lambda s: s.replace("33000,2,worker_cpu,99,10,12000", "33000,2,worker_cpu,99,10,-1"), "CPU"),
    (lambda s: s.replace("28000,1,caller_cpu", "28000,2,caller_cpu"), "thread"),
    (lambda s: s.replace("28000,1,caller_cpu,1,0,6000", "28000,1,caller_cpu,1,0,28000"), "CPU"),
])
def test_invalid_trace_is_not_used_for_attribution(capture, damage, diagnostic):
    text = capture.read_text().replace('"events": 28', '"events": 30')
    capture.write_text(damage(text))
    result = analyze(capture)
    assert result.returncode != 0 and diagnostic in result.stderr


def test_receipt_correlates_native_process_and_arrival(capture, tmp_path):
    capture.write_text(capture.read_text().replace('"events": 28', '"events": 30'))
    receipt = tmp_path / "receipt.json"
    record = {"pid": 1, "returncode": 0, "stderr": "", "stdout": json.dumps({
        "short_samples": [{"thread_id": 1, "scheduled_us": 100, "submitted_s": .00012, "completed_s": .00016}]})}
    receipt.write_text(json.dumps(record))
    result = analyze(capture, "--receipt", receipt)
    assert result.returncode == 0, result.stderr
    short = json.loads(result.stdout)["short_queries"][0]
    assert short["index"] == 0 and short["arrival_lag_us"] == pytest.approx(20)
    assert short["actual_latency_us"] == pytest.approx(40)
    assert short["scheduled_latency_us"] == pytest.approx(60)
    capture.rename(tmp_path / "tasks-1-42.csv")
    by_pid = analyze(tmp_path, "--receipt", receipt)
    assert by_pid.returncode == 0, by_pid.stderr
    record["pid"] = 2
    receipt.write_text(json.dumps(record))
    bad = analyze(tmp_path / "tasks-1-42.csv", "--receipt", receipt)
    assert bad.returncode != 0 and "PID" in bad.stderr


@pytest.mark.parametrize("cpu", [True, False])
def test_short_task_counts_distinguish_cpu_from_io(capture, cpu):
    text = capture.read_text().replace('"events": 28', '"events": 30')
    if not cpu:
        text = text.replace("context_ready,99,0,1", "context_ready,99,0,0")
        text = text.replace(",entry_ready,", ",entry_locked,")
        text = text.replace(",99,10,1\n", ",99,10,0\n")
    capture.write_text(text)
    result = analyze(capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    if cpu:
        assert report["task_us"]["cpu"]["entry_to_ready_us"]["median"] == 1
        assert "entry_to_locked_us" not in report["task_us"]["cpu"]
    else:
        assert report["task_us"]["io"]["entry_to_locked_us"]["median"] == 1
        assert "entry_to_ready_us" not in report["task_us"]["io"]
    report = json.loads(result.stdout)
    short = report["short_queries"][0]
    assert short["cpu_tasks"] == int(cpu)
    assert short["io_tasks"] == int(not cpu)
    assert report["short_task_counts"]["cpu"]["max"] == int(cpu)
    assert report["short_task_counts"]["io"]["max"] == int(not cpu)


def test_replays_v3_cpu_capture_with_locked_entry_and_rejects_invalid_entries(capture):
    legacy = capture.read_text().replace('"events": 28', '"events": 30').replace(",entry_ready,", ",entry_locked,")
    capture.write_text(legacy)
    result = analyze(capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    assert report["task_us"]["cpu"]["entry_to_locked_us"]["median"] == 1
    assert "entry_to_ready_us" not in report["task_us"]["cpu"]

    missing_entry = legacy.replace('"events": 30', '"events": 29').replace("13000,2,entry_locked,99,10,1\n", "")
    capture.write_text(missing_entry)
    bad = analyze(capture)
    assert bad.returncode != 0 and "incomplete task" in bad.stderr

    both_entries = legacy.replace('"events": 30', '"events": 31').replace(
        "13000,2,entry_locked,99,10,1\n",
        "13000,2,entry_locked,99,10,1\n13500,2,entry_ready,99,10,1\n",
    )
    capture.write_text(both_entries)
    bad = analyze(capture)
    assert bad.returncode != 0 and "conflicting CPU entry events" in bad.stderr

    io_with_ready = legacy.replace("context_ready,99,0,1", "context_ready,99,0,0").replace(
        ",99,10,1\n", ",99,10,0\n"
    ).replace(",entry_locked,", ",entry_ready,")
    capture.write_text(io_with_ready)
    bad = analyze(capture)
    assert bad.returncode != 0 and "unexpected entry_ready on I/O task" in bad.stderr


def test_repeated_wait_does_not_replace_first_wakeup(capture):
    text = capture.read_text().replace('"events": 28', '"events": 33')
    text = text.replace("28000,1,caller_cpu", "27500,1,wait_begin,99,0,0\n"
                        "27600,1,wait_ready,99,0,0\n27700,1,wait_return,99,0,0\n28000,1,caller_cpu")
    capture.write_text(text)
    result = analyze(capture)
    assert result.returncode == 0, result.stderr
    short = json.loads(result.stdout)["short_queries"][0]
    assert short["done_to_wait_ready_us"] == 5
    assert short["return_to_caller_end_us"] == .3


@pytest.fixture
def initialized_capture(capture):
    header, *rows = capture.read_text().splitlines()
    columns, *rows = rows
    rows += '''14100,2,initialization_begin,99,10,1
14200,2,initialization_owner,99,10,1
16000,2,initialization_built,99,10,1
16500,2,initialization_cpu,99,10,1200
16500,2,initialization_end,99,10,1
13010,1,context_ready,99,0,3
13020,1,task_submit,99,11,3
13030,3,worker_begin,99,11,3
13040,3,runtime_begin,99,11,3
13050,3,entry_ready,99,11,3
13500,3,invoke_begin,99,11,3
13900,3,initialization_begin,99,11,3
16800,3,initialization_cpu,99,11,500
16800,3,initialization_end,99,11,3
17000,3,invoke_end,99,11,3
17500,3,complete_begin,99,11,3
18000,3,complete_locked,99,11,3
18500,3,complete_unlocked,99,11,3
19000,3,runtime_end,99,11,3
19500,3,body_end,99,11,3
19800,3,captures_released,99,11,3
20000,3,worker_cpu,99,11,3500
20000,3,worker_end,99,11,3'''.splitlines()
    metadata = json.loads(header)
    metadata["events"] = len(rows)
    rows.sort(key=lambda row: int(row.partition(",")[0]))
    capture.write_text(json.dumps(metadata) + "\n" + columns + "\n" + "\n".join(rows) + "\n")
    return capture


def test_initialization_distinguishes_builder_from_overlapping_context(initialized_capture):
    result = analyze(initialized_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    owner, other = sorted(report["initialization_scopes"], key=lambda row: row["task_id"])
    assert owner["role"] == "owner" and owner["build_us"] == 1.8
    assert owner["scope_us"] == 2.4 and owner["cpu_us"] == 1.2
    assert other["role"] == "overlap" and other["scope_us"] == 2.9
    assert other["cpu_us"] == .5 and other["non_cpu_us"] == 2.4
    assert report["initialization"]["owner"]["scope_us"]["count"] == 1
    assert report["initialization"]["overlap"]["scope_us"]["count"] == 1


def test_initialization_reports_whole_dispatch_cost(initialized_capture):
    result = analyze(initialized_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    owner, other = sorted(report["initialization_scopes"], key=lambda row: row["task_id"])
    assert owner["worker_cpu_us"] == 12
    assert owner["worker_service_us"] == 22
    assert owner["invoke_us"] == 3
    assert other["worker_cpu_us"] == 3.5
    assert other["worker_service_us"] == 6.97
    assert other["invoke_us"] == 3.5
    assert report["initialization"]["overlap"]["worker_cpu_us"]["median"] == 3.5
    assert owner["construction_us"] is None and owner["post_construction_us"] is None
    assert "initialization_construction_us" not in report["short_queries"][0]
    assert "initialization_post_construction_us" not in report["short_queries"][0]


def test_initialization_splits_construction_from_remaining_setup(initialized_capture):
    rows = initialized_capture.read_text().splitlines()
    metadata = json.loads(rows[0])
    rows.insert(rows.index('16000,2,initialization_built,99,10,1'),
                '15000,2,initialization_constructed,99,10,1')
    metadata['events'] += 1
    initialized_capture.write_text(json.dumps(metadata) + '\n' + '\n'.join(rows[1:]) + '\n')
    result = analyze(initialized_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    owner, other = sorted(report['initialization_scopes'], key=lambda row: row['task_id'])
    assert owner['construction_us'] == .8
    assert owner['post_construction_us'] == 1
    assert other['construction_us'] is None and other['post_construction_us'] is None
    assert report['short_queries'][0]['initialization_construction_us'] == .8
    assert report['short_queries'][0]['initialization_post_construction_us'] == 1


@pytest.mark.parametrize('task,ns', [(10, 14150), (10, 16001), (11, 15000)])
def test_initialization_rejects_invalid_construction_boundary(initialized_capture, task, ns):
    rows = initialized_capture.read_text().splitlines()
    metadata = json.loads(rows[0])
    body = rows[2:] + [f'{ns},{2 if task == 10 else 3},initialization_constructed,99,{task},{1 if task == 10 else 3}']
    body.sort(key=lambda row: int(row.partition(',')[0]))
    metadata['events'] = len(body)
    initialized_capture.write_text(json.dumps(metadata) + '\n' + rows[1] + '\n' + '\n'.join(body) + '\n')
    result = analyze(initialized_capture)
    assert result.returncode != 0 and 'construction boundary' in result.stderr


@pytest.mark.parametrize("publication_ns,valid", [(16300, False), (16600, True)])
def test_initialization_ends_before_publishing_task_executes(initialized_capture, publication_ns, valid):
    header, columns, *rows = initialized_capture.read_text().splitlines()
    # The other context is still initializing at 16800. Only the publisher's
    # own scope must end before publication, not every scope in the query.
    rows.append(f"{publication_ns},2,output_publish,99,0,0")
    rows.sort(key=lambda row: int(row.partition(",")[0]))
    metadata = json.loads(header)
    metadata["events"] = len(rows)
    initialized_capture.write_text(json.dumps(metadata) + "\n" + columns + "\n" + "\n".join(rows) + "\n")
    result = analyze(initialized_capture)
    if valid:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode != 0 and "initialization overlaps output publication" in result.stderr


@pytest.mark.parametrize("before,after,diagnostic", [
    ("16500,2,initialization_end,99,10,1\n", "", "incomplete initialization"),
    ("16000,2,initialization_built,99,10,1\n", "", "initialization owner"),
    ("14200,2,initialization_owner,99,10,1\n16000,2,initialization_built,99,10,1\n",
        "", "initialization owner is missing"),
    ("initialization_cpu,99,11,500", "initialization_cpu,99,11,50000", "CPU"),
    ("14100,2,initialization_begin", "13950,2,initialization_begin", "outside its invocation"),
    ("16500,2,initialization_cpu", "16499,2,initialization_cpu", "differs from scope end"),
    ("14200,2,initialization_owner", "16001,2,initialization_owner", "out of order"),
    ("worker_cpu,99,10,12000", "worker_cpu,99,10,1000", "exceeds worker CPU"),
    ("13900,3,initialization_begin,99,11,3\n", "13900,3,initialization_begin,99,11,3\n"
        "14500,3,initialization_owner,99,11,3\n15800,3,initialization_built,99,11,3\n",
        "multiple initialization owners"),
])
def test_incomplete_initialization_is_not_attributed(initialized_capture, before, after, diagnostic):
    text = initialized_capture.read_text().replace(before, after)
    header, *rows = text.splitlines()
    metadata = json.loads(header)
    metadata["events"] = len(rows) - 1
    columns, *rows = rows
    rows.sort(key=lambda row: int(row.partition(",")[0]))
    initialized_capture.write_text(json.dumps(metadata) + "\n" + columns + "\n" + "\n".join(rows) + "\n")
    result = analyze(initialized_capture)
    assert result.returncode != 0 and diagnostic in result.stderr


def test_initialization_after_construction_is_not_labeled_overlap(initialized_capture):
    header, columns, *rows = initialized_capture.read_text().splitlines()
    rows = [row.replace("13900,3,initialization_begin", "16200,3,initialization_begin") for row in rows]
    rows.sort(key=lambda row: int(row.partition(",")[0]))
    initialized_capture.write_text(header + "\n" + columns + "\n" + "\n".join(rows) + "\n")
    result = analyze(initialized_capture)
    assert result.returncode == 0, result.stderr
    report = json.loads(result.stdout)
    other = next(row for row in report["initialization_scopes"] if row["task_id"] == 11)
    assert other["role"] == "after_build" and other["scope_us"] == .6
    assert report["initialization"]["overlap"]["scope_us"]["count"] == 0
