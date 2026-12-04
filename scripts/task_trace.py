#!/usr/bin/env -S uv run --no-sync python
"""Report wall time and thread CPU time from scheduler traces."""
import argparse
import csv
import json
import math
from pathlib import Path
from statistics import median
import cancellation


TASK_SPANS = {
    "ready_to_submit_us": ("ready", "task_submit"),
    "submit_to_worker_us": ("task_submit", "worker_begin"),
    "entry_to_locked_us": ("runtime_begin", "entry_locked"),
    "entry_to_ready_us": ("runtime_begin", "entry_ready"),
    "invoke_us": ("invoke_begin", "invoke_end"),
    "initialization_us": ("initialization_begin", "initialization_end"),
    "initialization_build_us": ("initialization_owner", "initialization_built"),
    "initialization_construction_us": ("initialization_owner", "initialization_constructed"),
    "initialization_post_construction_us": ("initialization_constructed", "initialization_built"),
    "complete_mutex_us": ("complete_begin", "complete_locked"),
    "complete_locked_us": ("complete_locked", "complete_unlocked"),
    "completion_pump_us": ("complete_unlocked", "runtime_end"),
    "runtime_to_settled_us": ("runtime_end", "worker_end"),
    "capture_release_us": ("body_end", "captures_released"),
    "settlement_us": ("captures_released", "worker_end"),
    "worker_service_us": ("worker_begin", "worker_end"),
}
TASK_COSTS = tuple(TASK_SPANS) + ("worker_cpu_us", "worker_non_cpu_us",
                                  "initialization_cpu_us", "initialization_non_cpu_us")
QUERY_SPANS = {
    "create_to_queue_us": ("query_create", "query_queue"),
    "admission_us": ("query_queue", "query_admit"),
    # Includes notification, scheduling and mutex reacquisition; not pure OS wakeup.
    "done_to_wait_ready_us": ("query_done", "wait_ready"),
    "wait_return_us": ("wait_ready", "wait_return"),
    "output_publish_to_ready_us": ("output_publish", "output_wait_ready"),
    "output_handoff_us": ("output_wait_ready", "output_handoff"),
    "output_export_wait_us": ("output_export_begin", "output_export_locked"),
    "output_export_locked_us": ("output_export_locked", "output_export_end"),
    "output_to_done_us": ("output_publish", "query_done"),
}

HANDOFF_BLOCKERS = ("terminal", "not_ready", "cpu_capacity", "pending_read",
                    "query_order", "context_order")


def handoff_counts(queries):
    result = dict(attempts=0, reserved=0, borrowed=0, fallback=0, errors=0,
                  running_context=0, pending_read_only=0,
                  blocked_by=dict.fromkeys(HANDOFF_BLOCKERS, 0),
                  first_blocker=dict.fromkeys(HANDOFF_BLOCKERS, 0))
    for query in queries:
        for event, value in query.get("read_handoff_events", []):
            if event != "read_handoff":
                result[{"read_borrowed": "borrowed", "read_fallback": "fallback",
                        "read_handoff_error": "errors"}[event]] += 1
                continue
            result["attempts"] += 1
            flags = value & 63
            result["reserved"] += not flags
            result["pending_read_only"] += flags == 8
            result["running_context"] += bool(value & 64)
            first = True
            for bit, name in enumerate(HANDOFF_BLOCKERS):
                if flags & (1 << bit):
                    result["blocked_by"][name] += 1
                    if first:
                        result["first_blocker"][name] += 1
                        first = False
    return result


def span(events, begin, end):
    if begin not in events or end not in events:
        return None
    duration = events[end] - events[begin]
    if duration < 0:
        raise ValueError(f"backwards span: {begin} -> {end}")
    return duration / 1000


def cancellation_costs(queries, callers, result, detail, zstd_scopes=None):
    samples = cancellation.validate(result)
    by_index = {}
    for query in queries:
        caller = callers.get(query['caller'])
        if caller is not None and not caller['short']:
            index = caller['index']
            if index in by_index:
                raise ValueError('cancellation attribution has multiple queries per caller')
            by_index[index] = query
    if set(by_index) != set(range(len(samples))):
        raise ValueError('cancellation query attribution differs from receipt')
    rows = []
    for sample in samples:
        query = by_index[sample['index']]
        events = query['events']
        begin = sample['request_begin_ns']
        done = events['query_done']
        if not (sample['issue_ns'] <= events['query_create'] <= begin and done <= sample['observed_ns']):
            raise ValueError('cancellation query completion or clock attribution differs')
        if sample['outcome'] == 'cancelled' and done < begin:
            raise ValueError('cancellation targets an already finished query')
        row = dict(sample, query_id=query['id'], **cancellation.intervals(sample),
                   admitted_at_request=events.get('query_admit', done) <= begin < done,
                   published_at_request='output_publish' in events and events['output_publish'] <= begin,
                   query_drain_us=max(0, done - begin) / 1000)
        if detail == 'tasks':
            tasks = query['tasks']
            pending = [t for t in tasks if t['events']['task_submit'] <= begin < t['events']['worker_end']]
            running = [t for t in pending if t['events'].get('invoke_begin', begin + 1) <= begin <
                       t['events'].get('invoke_end', begin)]
            cpu = [t for t in running if t['value'] & 1]
            initializing = sum(t['events'].get('initialization_begin', begin + 1) <= begin <
                               t['events'].get('initialization_end', begin) for t in cpu)
            end = max((t['events']['worker_end'] for t in tasks), default=begin)
            invoke_end = max((t['events']['invoke_end'] for t in tasks
                              if 'invoke_end' in t['events']), default=min(begin, done))
            if invoke_end > done:
                raise ValueError('cancellation completion precedes final invocation')
            row.update(pending_at_request=len(pending), cpu_at_request=len(cpu),
                       io_at_request=len(running) - len(cpu), initializing_cpu_at_request=initializing,
                       after_initialization_cpu_at_request=len(cpu) - initializing,
                       last_invoke_end_us=max(0, invoke_end - begin) / 1000,
                       post_invoke_drain_us=max(0, done - max(begin, invoke_end)) / 1000,
                       worker_drain_us=max(0, end - begin) / 1000,
                       worker_tail_us=max(0, end - sample['observed_ns']) / 1000)
            if zstd_scopes is not None:
                scopes = [s for s in zstd_scopes if s['query_id'] == query['id']]
                final = max((t for t in tasks if 'invoke_end' in t['events']),
                            key=lambda t: t['events']['invoke_end'], default=None)
                row.update(zstd_at_request=sum(s['begin_ns'] <= begin < s['end_ns'] for s in scopes),
                           last_zstd_end_us=max((max(0, s['end_ns'] - begin) / 1000 for s in scopes), default=0),
                           last_invoke_zstd_after_request_us=sum(
                               max(0, s['end_ns'] - max(begin, s['begin_ns'])) for s in scopes
                               if final is not None and s['task_id'] == final['id']) / 1000)
        else:
            row.update(dict.fromkeys(('pending_at_request', 'cpu_at_request', 'io_at_request',
                'initializing_cpu_at_request', 'after_initialization_cpu_at_request',
                'last_invoke_end_us', 'post_invoke_drain_us',
                'worker_drain_us', 'worker_tail_us')))
        rows.append(row)
    summary = cancellation.summarize(samples)
    for outcome in ('cancelled', 'completed'):
        keys = ['query_drain_us', 'worker_drain_us', 'worker_tail_us',
                'last_invoke_end_us', 'post_invoke_drain_us']
        if zstd_scopes is not None:
            keys += ['last_zstd_end_us', 'last_invoke_zstd_after_request_us']
        for key in keys:
            summary[outcome + '_us'][key] = (
                None if detail == 'queries' and key != 'query_drain_us' else
                cancellation.distribution([row[key] for row in rows if row['outcome'] == outcome]))
    return dict(summary, samples=rows)


def distribution(values):
    values = sorted(values)
    if not values:
        return {"count": 0}
    return {"count": len(values), "median": median(values),
            "p99": values[min(len(values) - 1, int(len(values) * .99))], "max": values[-1]}


def context_worker_counts(queries, callers):
    names = ("cpu_task_entries", "cpu_invocations", "io_invocations", "contexts",
             "resumptions", "worker_changes", "same_worker_resumptions",
             "io_to_cpu", "io_to_cpu_same_worker", "io_to_cpu_changed_worker")
    groups = {name: dict.fromkeys(names, 0)
              for name in ("overall", "short", "long", "unattributed")}
    distinct = {name: [] for name in groups}
    for query in queries:
        kind = ("short" if callers[query["caller"]]["short"] else "long") if query["caller"] else "unattributed"
        buckets = [groups["overall"], groups[kind]]
        for bucket in buckets:
            bucket["cpu_task_entries"] += sum(bool(task["value"] & 1) for task in query["tasks"])
        invoked = []
        for task in query["tasks"]:
            events = task["events"]
            if ("invoke_begin" in events) != ("invoke_end" in events):
                role = "CPU" if task["value"] & 1 else "I/O"
                raise ValueError(f"incomplete {role} invocation")
            if "invoke_begin" in events:
                invoked.append(task)
        last_cpu, last_role, workers = {}, {}, {}
        for task in sorted(invoked, key=lambda item: item["events"]["invoke_begin"]):
            context, cpu, tid = task["value"] >> 1, bool(task["value"] & 1), task["tid"]
            if cpu:
                previous = last_cpu.get(context)
                if previous and previous[1] > task["events"]["invoke_begin"]:
                    raise ValueError("overlapping CPU context invocations")
                prior_role = last_role.get(context)
                for bucket in buckets:
                    bucket["cpu_invocations"] += 1
                    if previous:
                        bucket["resumptions"] += 1
                        bucket["worker_changes" if previous[0] != tid else "same_worker_resumptions"] += 1
                    else:
                        bucket["contexts"] += 1
                    if prior_role and not prior_role[0]:
                        bucket["io_to_cpu"] += 1
                        bucket["io_to_cpu_same_worker" if prior_role[1] == tid else "io_to_cpu_changed_worker"] += 1
                workers.setdefault(context, set()).add(tid)
                last_cpu[context] = tid, task["events"]["invoke_end"]
            else:
                for bucket in buckets:
                    bucket["io_invocations"] += 1
            last_role[context] = cpu, tid
        sizes = [len(tids) for tids in workers.values()]
        distinct["overall"].extend(sizes)
        distinct[kind].extend(sizes)
    for name, bucket in groups.items():
        bucket["distinct_workers_per_context"] = distribution(distinct[name])
    return groups


def cpu_costs(wall_us, cpu_ns, resolution_ns):
    if cpu_ns < 0 or cpu_ns > wall_us * 1000 + 2 * resolution_ns:
        raise ValueError("CPU time exceeds its scope wall interval or is negative")
    # Differencing rounded CPU samples can exceed wall time within the clock resolution.
    return cpu_ns / 1000, max(0, wall_us - cpu_ns / 1000)


def replay(path, receipt=None):
    record = json.loads(receipt.read_text()) if receipt else None
    if path.is_dir():
        if record is None:
            raise ValueError("selecting a trace directory requires a process receipt")
        matches = list(path.glob(f"tasks-{record['pid']}-*.csv"))
        if len(matches) != 1:
            raise ValueError(f"expected one trace for receipt PID {record['pid']}, got {len(matches)}")
        path = matches[0]
    callers, live_queries, queries, tasks, threads = {}, {}, [], {}, set()
    count, previous = 0, -1
    with path.open() as source:
        metadata = json.loads(next(source))
        if metadata["format"] != "quixote-task-trace-v3":
            raise ValueError("unrecognized trace format")
        detail = metadata["detail"]
        if detail not in ("tasks", "queries"):
            raise ValueError("invalid trace detail")
        zstd_enabled = metadata.get('zstd_scopes', False)
        if type(zstd_enabled) is not bool:
            raise ValueError('invalid Zstd scope coverage')
        resolution = metadata["thread_cpu_resolution_ns"]
        if type(resolution) is not int or resolution <= 0 or metadata["clock_error"] is not False:
            raise ValueError("invalid thread CPU clock capture")
        if metadata["dropped"]:
            raise ValueError("trace overflow: attribution is invalid")
        rows = csv.DictReader(source)
        if rows.fieldnames != ["ns", "tid", "event", "object", "task", "value"]:
            raise ValueError("invalid trace columns")
        for row in rows:
            count += 1
            ns, tid, obj, task, value = (int(row[key]) for key in ("ns", "tid", "object", "task", "value"))
            event = row["event"]
            if detail == "queries" and (event == "context_ready" or task and event != "query_create"):
                raise ValueError("worker event conflicts with query-only detail")
            if ns < previous:
                raise ValueError("events are not in clock order")
            previous = ns
            threads.add(tid)
            if event == "caller_begin":
                if obj in callers:
                    raise ValueError("duplicate caller ID")
                callers[obj] = {"begin": ns, "tid": tid, "short": bool(value & 1), "index": value >> 1, "queries": []}
            elif event == "caller_cpu":
                caller = callers[obj]
                if tid != caller["tid"]:
                    raise ValueError("caller CPU sample changed thread")
                if "cpu_ns" in caller:
                    raise ValueError("duplicate caller CPU sample")
                caller.update(cpu_ns=value, cpu_sample_ns=ns)
            elif event == "caller_end":
                caller = callers[obj]
                if tid != caller["tid"]:
                    raise ValueError("caller end changed thread")
                if "end" in caller:
                    raise ValueError("duplicate caller_end")
                caller["end"] = ns
            elif event == "query_create":
                if obj in live_queries and "query_done" not in live_queries[obj]["events"]:
                    raise ValueError("query address reused before completion")
                query = {"id": len(queries) + 1, "object": obj, "caller": task, "creator_tid": tid,
                         "events": {event: ns}, "ready": {}, "tasks": [], "waits": {}}
                queries.append(query)
                live_queries[obj] = query
                if task:
                    callers[task]["queries"].append(query)
            elif event in ("read_handoff", "read_borrowed", "read_fallback", "read_handoff_error"):
                if task or value < 0 or value >= (1 << 64) or event == "read_handoff" and value & 128:
                    raise ValueError("invalid read handoff flags")
                live_queries[obj].setdefault("read_handoff_events", []).append((event, value))
            elif event == "context_ready":
                live_queries[obj]["ready"].setdefault(value, ns)
            elif event == "task_submit":
                if task in tasks:
                    raise ValueError("duplicate task ID")
                query = live_queries[obj]
                if value not in query["ready"]:
                    raise ValueError("task_submit without context_ready")
                entry = {"id": task, "object": obj, "value": value, "query_id": query['id'],
                         "events": {event: ns, "ready": query["ready"].pop(value)}}
                tasks[task] = entry
                query["tasks"].append(entry)
            elif task:
                entry = tasks[task]
                if entry["object"] != obj or (event not in ("worker_cpu", "initialization_cpu") and entry["value"] != value):
                    raise ValueError("task ownership changed")
                if event == "worker_begin":
                    entry["tid"] = tid
                elif entry.get("tid") != tid:
                    raise ValueError("worker CPU scope changed thread")
                if event in ('zstd_begin', 'zstd_end'):
                    if not zstd_enabled:
                        raise ValueError('Zstd scope coverage is not declared')
                    entry.setdefault('zstd_events', []).append((event, ns))
                    continue
                if event in entry["events"]:
                    raise ValueError(f"duplicate task event: {event}; missing worker_end?")
                entry["events"][event] = ns
                if event == "worker_cpu":
                    entry["cpu_ns"] = value
                elif event == "initialization_cpu":
                    entry["initialization_cpu_ns"] = value
            else:
                query = live_queries[obj]
                events = query["events"]
                if event in ("wait_begin", "wait_ready", "wait_return"):
                    prior = query["waits"].get(tid, "wait_return")
                    expected = {"wait_begin": "wait_return", "wait_ready": "wait_begin", "wait_return": "wait_ready"}
                    if prior != expected[event]:
                        raise ValueError(f"incomplete or overlapping wait: query {query['id']}, thread {tid}, "
                                         f"{prior} -> {event} at {ns}")
                    query["waits"][tid] = event
                    events.setdefault(event, ns)
                    if event == "wait_return":
                        events["wait_last_return"] = ns
                    continue
                if event in events:
                    raise ValueError(f"duplicate query event: {event}")
                events[event] = ns
                if event == "output_publish":
                    query["publisher_tid"] = tid
                elif event == "query_done":
                    query["completion_tid"] = tid
    if count != metadata["events"]:
        raise ValueError("event count differs from capture header")

    metrics = {"cpu": {}, "io": {}}
    zstd_scopes = [] if zstd_enabled and detail == 'tasks' else None
    required_common = {"task_submit", "worker_begin", "runtime_begin",
                       "complete_begin", "complete_locked", "complete_unlocked", "runtime_end",
                       "body_end", "captures_released", "worker_cpu", "worker_end"}
    for task in tasks.values():
        events = task["events"]
        missing = required_common - events.keys()
        if task["value"] & 1:
            entry_events = {"entry_ready", "entry_locked"} & events.keys()
            if not entry_events:
                missing.add("entry_ready")
            elif len(entry_events) > 1:
                raise ValueError("conflicting CPU entry events: both entry_locked and entry_ready")
        else:
            if "entry_ready" in events:
                raise ValueError("unexpected entry_ready on I/O task")
            if "entry_locked" not in events:
                missing.add("entry_locked")
        if missing:
            raise ValueError(f"incomplete task: missing {sorted(missing)}")
        task["costs"] = {}
        zstd_begin = None
        for event, ns in task.get('zstd_events', []):
            if event == 'zstd_begin':
                if zstd_begin is not None:
                    raise ValueError('overlapping Zstd scopes')
                zstd_begin = ns
            else:
                if zstd_begin is None:
                    raise ValueError('Zstd scope end has no begin')
                if not (events.get('invoke_begin', ns + 1) <= zstd_begin <= ns <=
                        events.get('invoke_end', ns - 1)):
                    raise ValueError('Zstd scope is outside its invocation')
                zstd_scopes.append(dict(query_id=task['query_id'],
                                        task_id=task['id'], tid=task['tid'],
                                        begin_ns=zstd_begin, end_ns=ns, scope_us=(ns - zstd_begin) / 1000))
                zstd_begin = None
        if zstd_begin is not None:
            raise ValueError('incomplete Zstd scope')
        initialization = {name for name in events if name.startswith("initialization_")}
        if initialization:
            if not {"initialization_begin", "initialization_end", "initialization_cpu"} <= initialization:
                raise ValueError("incomplete initialization scope")
            if ("initialization_owner" in initialization) != ("initialization_built" in initialization):
                raise ValueError("incomplete initialization owner")
            if not (events["invoke_begin"] <= events["initialization_begin"] <=
                    events["initialization_end"] <= events["invoke_end"]):
                raise ValueError("initialization scope is outside its invocation")
            if events["initialization_cpu"] != events["initialization_end"]:
                raise ValueError("initialization CPU sample differs from scope end")
            if "initialization_owner" in initialization and not (
                    events["initialization_begin"] <= events["initialization_owner"] <=
                    events["initialization_built"] <= events["initialization_end"]):
                raise ValueError("initialization owner events are out of order")
            if "initialization_constructed" in initialization and not (
                    "initialization_owner" in initialization and
                    events["initialization_owner"] <= events["initialization_constructed"] <=
                    events["initialization_built"]):
                raise ValueError("invalid initialization construction boundary")
        group = metrics["cpu" if task["value"] & 1 else "io"]
        for name, endpoints in TASK_SPANS.items():
            duration = span(task["events"], *endpoints)
            if duration is not None:
                task["costs"][name] = duration
        if task["events"]["worker_cpu"] != task["events"]["worker_end"]:
            raise ValueError("worker CPU sample differs from scope end")
        task["costs"]["worker_cpu_us"], task["costs"]["worker_non_cpu_us"] = cpu_costs(
            task["costs"]["worker_service_us"], task["cpu_ns"], resolution)
        if initialization:
            task["costs"]["initialization_cpu_us"], task["costs"]["initialization_non_cpu_us"] = cpu_costs(
                task["costs"]["initialization_us"], task["initialization_cpu_ns"], resolution)
            if task["initialization_cpu_ns"] > task["cpu_ns"] + 2 * resolution:
                raise ValueError("initialization CPU exceeds worker CPU")
        for name, duration in task["costs"].items():
            group.setdefault(name, []).append(duration)
    shorts, initialization_scopes, query_phases = [], [], []
    for query in queries:
        if "query_done" not in query["events"]:
            raise ValueError("incomplete query: missing query_done")
        if any(state != "wait_return" for state in query["waits"].values()):
            raise ValueError("incomplete query wait")
        events = query["events"]
        exported = {name for name in events if name.startswith("output_export_")}
        if exported:
            if exported != {"output_export_begin", "output_export_locked", "output_export_end"}:
                raise ValueError("incomplete output export scope")
            if not (events["output_wait_ready"] <= events["output_export_begin"] <=
                    events["output_export_locked"] <= events["output_export_end"] <= events["output_handoff"]):
                raise ValueError("output export scope is outside its handoff")
        caller = callers[query["caller"]] if query["caller"] else None
        phase_costs = {name: duration for name, endpoints in QUERY_SPANS.items()
                      if (duration := span(events, *endpoints)) is not None}
        if caller:
            phase_costs["caller_to_create_us"] = (events["query_create"] - caller["begin"]) / 1000
        query_phases.append(dict(query_id=query["id"], caller_id=query["caller"],
            query_create_thread_id=query["creator_tid"], query_done_thread_id=query["completion_tid"],
            short=caller["short"] if caller else None, index=caller["index"] if caller else None,
            events=events, costs=phase_costs))
        initialized = [task for task in query["tasks"] if "initialization_begin" in task["events"]]
        owners = [task for task in initialized if "initialization_owner" in task["events"]]
        if len(owners) > 1:
            raise ValueError("multiple initialization owners in one query")
        if initialized and not owners:
            raise ValueError("initialization owner is missing")
        for task in initialized:
            published = query["events"].get("output_publish")
            if (task["tid"] == query.get("publisher_tid") and
                    task["events"]["worker_begin"] <= published <= task["events"]["worker_end"] and
                    task["events"]["initialization_end"] > published):
                raise ValueError("initialization overlaps output publication in the publishing task")
            costs = task["costs"]
            role = "owner" if task is owners[0] else (
                "overlap" if task["events"]["initialization_begin"] <
                owners[0]["events"]["initialization_built"] else "after_build")
            initialization_scopes.append(dict(query_id=query["id"], task_id=task["id"],
                short=callers[query["caller"]]["short"] if query["caller"] else None, role=role,
                scope_us=costs["initialization_us"], cpu_us=costs["initialization_cpu_us"],
                non_cpu_us=costs["initialization_non_cpu_us"],
                build_us=costs.get("initialization_build_us"),
                construction_us=costs.get("initialization_construction_us"),
                post_construction_us=costs.get("initialization_post_construction_us"),
                worker_cpu_us=costs["worker_cpu_us"],
                worker_service_us=costs["worker_service_us"], invoke_us=costs["invoke_us"]))
    for caller_id, caller in callers.items():
        if "end" not in caller:
            raise ValueError("incomplete caller: missing caller_end")
        if "cpu_ns" not in caller or caller["cpu_sample_ns"] != caller["end"]:
            raise ValueError("incomplete caller CPU sample")
        caller_wall = (caller["end"] - caller["begin"]) / 1000
        caller_cpu, caller_non_cpu = cpu_costs(caller_wall, caller["cpu_ns"], resolution)
        if not caller["short"]:
            continue
        if len(caller["queries"]) != 1:
            raise ValueError("short caller must own one query")
        query = caller["queries"][0]
        costs = {name: sum(task["costs"].get(name, 0) for task in query["tasks"])
                 for name in TASK_COSTS} if detail == "tasks" else {}
        for name in ("initialization_construction_us", "initialization_post_construction_us"):
            if not any(name in task["costs"] for task in query["tasks"]):
                costs.pop(name, None)
        costs.update({name: duration for name, endpoints in QUERY_SPANS.items()
                      if (duration := span(query["events"], *endpoints)) is not None})
        costs.update(read_handoff=handoff_counts([query]),
                     caller_id=caller_id, index=caller["index"], query_id=query["id"],
                     caller_thread_id=caller["tid"],
                     query_done_thread_id=query["completion_tid"],
                     caller_total_us=caller_wall, caller_cpu_us=caller_cpu,
                     caller_non_cpu_us=caller_non_cpu,
                     caller_to_create_us=(query["events"]["query_create"] - caller["begin"]) / 1000)
        if detail == "tasks":
            costs["cpu_tasks"] = sum(bool(task["value"] & 1) for task in query["tasks"])
            costs["io_tasks"] = len(query["tasks"]) - costs["cpu_tasks"]
        if "wait_last_return" in query["events"]:
            costs["return_to_caller_end_us"] = (caller["end"] - query["events"]["wait_last_return"]) / 1000
        shorts.append(costs)
    cancelled = None
    if receipt:
        if record["pid"] != metadata["pid"]:
            raise ValueError("receipt PID differs from native trace PID")
        if record.get("error") or record["returncode"] or record["stderr"]:
            raise ValueError("receipt contains a failed process")
        samples = json.loads(record["stdout"])["short_samples"]
        result = json.loads(record['stdout'])
        if 'cancel_samples' in result:
            cancelled = cancellation_costs(queries, callers, result, detail, zstd_scopes)
        if sorted(row["index"] for row in shorts) != list(range(len(samples))):
            raise ValueError("trace and receipt have different short callers")
        for row in shorts:
            sample = samples[row["index"]]
            if sample["thread_id"] != row["caller_thread_id"]:
                raise ValueError("receipt caller thread differs from trace")
            submitted, completed = sample["submitted_s"] * 1e6, sample["completed_s"] * 1e6
            if not all(map(math.isfinite, (submitted, completed))) or not completed >= submitted >= sample["scheduled_us"]:
                raise ValueError("invalid arrival times")
            row.update(arrival_lag_us=submitted - sample["scheduled_us"],
                       actual_latency_us=completed - submitted,
                       scheduled_latency_us=completed - sample["scheduled_us"])
            if row["caller_total_us"] > row["actual_latency_us"] + .001:
                raise ValueError("caller span exceeds receipt latency")
    short_names = list(QUERY_SPANS) + ["caller_total_us", "caller_to_create_us",
        "return_to_caller_end_us", "caller_cpu_us", "caller_non_cpu_us",
        "arrival_lag_us", "actual_latency_us", "scheduled_latency_us"]
    if detail == "tasks":
        short_names += list(TASK_SPANS) + ["worker_cpu_us", "worker_non_cpu_us",
            "initialization_cpu_us", "initialization_non_cpu_us"]
    return {"metadata": metadata, "queries": len(queries), "tasks": len(tasks) if detail == "tasks" else None,
            "zstd_scopes": sorted(zstd_scopes, key=lambda s: s['begin_ns']) if zstd_scopes is not None else None,
            "callers": len(callers), "native_threads": len(threads),
            "context_workers": context_worker_counts(queries, callers) if detail == "tasks" else None,
            "short_task_counts": {
                kind: distribution([row[kind + "_tasks"] for row in shorts])
                for kind in ("cpu", "io")} if detail == "tasks" else None,
            "query_phases": query_phases,
            "query_us": {kind: {name: distribution([
                row["costs"][name] for row in query_phases
                if row["short"] is short and name in row["costs"]])
                for name in list(QUERY_SPANS) + ["caller_to_create_us"]}
                for kind, short in (("short", True), ("long", False))},
            "initialization_scopes": initialization_scopes if detail == "tasks" else None,
            "initialization": {role: {
                name: distribution([row[name] for row in initialization_scopes
                                    if row["role"] == role and row[name] is not None])
                for name in ("scope_us", "cpu_us", "non_cpu_us", "build_us",
                             "worker_cpu_us", "worker_service_us", "invoke_us",
                             "construction_us", "post_construction_us")}
                for role in ("owner", "overlap", "after_build")} if detail == "tasks" else None,
            "task_us": {kind: {name: distribution(values) for name, values in group.items()}
                        for kind, group in metrics.items()} if detail == "tasks" else None,
            "short_us": {name: distribution([row[name] for row in shorts if name in row])
                         for name in short_names},
            "read_handoff": handoff_counts(queries), "short_queries": shorts,
            "cancellation": cancelled}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--receipt", type=Path, help="experiment process receipt, matched by native PID")
    args = parser.parse_args()
    print(json.dumps(replay(args.capture, args.receipt), indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
