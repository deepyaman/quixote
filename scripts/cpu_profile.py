#!/usr/bin/env -S uv run --no-sync python
"""Summarize exported xctrace Time Profiler samples."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import xml.etree.ElementTree as ET

from caller_trace import Table


def analyze(toc, samples, caller_image=None):
    targets = ET.parse(toc).findall("./run/info/target/process")
    if len(targets) != 1 or targets[0].get("return-exit-status") != "0":
        raise ValueError("native recording needs one successfully completed target")
    pid = int(targets[0].get("pid"))
    table = Table(samples, "time-profile")
    if not {"process", "thread-state", "weight", "core", "stack"} <= set(table.columns):
        raise ValueError("missing CPU sample columns")
    own = Counter()
    inclusive = Counter()
    own_cores = defaultdict(Counter)
    inclusive_cores = defaultdict(Counter)
    cores = Counter()
    missing_cores = Counter()
    unsymbolized_cores = Counter()
    images = {}
    leaf_sites = Counter()
    leaf_cores = defaultdict(Counter)
    caller_sites = Counter()
    caller_cores = defaultdict(Counter)
    total = missing = unsymbolized = count = 0

    def function(element):
        frame = table.resolve(element)
        binary = frame.find("binary")
        image_uuid = image_name = None
        if binary is not None:
            binary = table.resolve(binary)
            image_uuid, image_name = binary.get("UUID"), binary.get("name")
            image = dict(uuid=image_uuid, name=image_name,
                         load_address=binary.get("load-addr"), path=binary.get("path"))
            images[tuple(image.values())] = image
        name = frame.get("name", "")
        known = bool(name) and not name.startswith(("<", "0x"))
        if not known:
            name = frame.get("addr", "<unknown>")
        return (image_uuid, image_name, name), known

    for row in table.rows(pid):
        if row["thread-state"].text != "Running":
            continue
        weight = int(row["weight"].text)
        if weight <= 0:
            raise ValueError("expected positive sample weight")
        total += weight
        count += 1
        core = row["core"].get("fmt", "<unknown>")
        cores[core] += weight
        stack = row["stack"]
        if stack.tag == "tagged-backtrace":
            nested = stack.find("backtrace")
            if nested is not None:
                stack = table.resolve(nested)
            elif any(child.tag != "frame" for child in stack):
                raise ValueError("unexpected tagged CPU stack contents")
        elif stack.tag not in ("backtrace", "sentinel"):
            raise ValueError(f"unexpected CPU stack: {stack.tag}")
        if stack.tag == "sentinel" or not len(stack):
            missing += weight
            missing_cores[core] += weight
            continue
        frames = [function(frame) for frame in stack]
        leaf = table.resolve(stack[0])
        binary = leaf.find("binary")
        load = table.resolve(binary).get("load-addr") if binary is not None else None
        site = (frames[0][0], leaf.get("addr"), load)
        leaf_sites[site] += weight
        leaf_cores[site][core] += weight
        if caller_image is not None:
            for index, (key, _) in enumerate(frames[1:], 1):
                if key[0] != caller_image:
                    continue
                frame = table.resolve(stack[index])
                binary = table.resolve(frame.find("binary"))
                site = (frames[0][0], key, frame.get("addr"), binary.get("load-addr"))
                caller_sites[site] += weight
                caller_cores[site][core] += weight
                break
        own[frames[0][0]] += weight
        own_cores[frames[0][0]][core] += weight
        if not frames[0][1]:
            unsymbolized += weight
            unsymbolized_cores[core] += weight
        # Recursion must not count a sample more than once for a function.
        for key in {key for key, _ in frames}:
            inclusive[key] += weight
            inclusive_cores[key][core] += weight
    if not count:
        raise ValueError(f"no running samples for target PID {pid}")

    def milliseconds(counter):
        return {key: value / 1e6 for key, value in sorted(counter.items())}

    def ranked(counter, by_core):
        ordered = sorted(counter.items(), key=lambda item: (
            -item[1], tuple(value or "" for value in item[0])))
        return [dict(image_uuid=key[0], image=key[1], function=key[2],
                     sampled_ms=weight / 1e6, percent=100 * weight / total,
                     core_sampled_ms=milliseconds(by_core[key]))
                for key, weight in ordered[:20]]

    report = dict(pid=pid, scope="whole_process", sample_count=count,
                sampled_running_ms=total / 1e6, missing_stack_ms=missing / 1e6,
                unsymbolized_leaf_ms=unsymbolized / 1e6,
                core_sampled_ms=milliseconds(cores),
                missing_stack_core_ms=milliseconds(missing_cores),
                unsymbolized_leaf_core_ms=milliseconds(unsymbolized_cores),
                images=sorted(images.values(), key=lambda image: (
                    image["uuid"] or "", image["load_address"] or "", image["name"] or "")),
                self=ranked(own, own_cores), inclusive=ranked(inclusive, inclusive_cores),
                leaf_sites=[])
    for site, weight in leaf_sites.most_common():
        key, address, load = site
        offset = int(address, 0) - int(load, 0) if address is not None and load is not None else None
        report["leaf_sites"].append(dict(
            image_uuid=key[0], image=key[1], function=key[2],
            address=address, load_address=load, offset=offset,
            sampled_ms=weight / 1e6, percent=100 * weight / total,
            core_sampled_ms=milliseconds(leaf_cores[site])))
    if caller_image is not None:
        attributed = sum(caller_sites.values())
        report.update(caller_image_uuid=caller_image, caller_sampled_ms=attributed / 1e6,
                      unattributed_caller_ms=(total - attributed) / 1e6, caller_sites=[])
        for site, weight in caller_sites.most_common(50):
            leaf, caller, address, load = site
            offset = int(address, 0) - int(load, 0) if address is not None and load is not None else None
            report["caller_sites"].append(dict(
                leaf=dict(image_uuid=leaf[0], image=leaf[1], function=leaf[2]),
                caller=dict(image_uuid=caller[0], image=caller[1], function=caller[2],
                            address=address, load_address=load, offset=offset),
                sampled_ms=weight / 1e6, percent=100 * weight / total,
                core_sampled_ms=milliseconds(caller_cores[site])))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("toc", type=Path, help="xctrace table of contents XML")
    parser.add_argument("samples", type=Path, help="time-profile table XML")
    parser.add_argument("--caller-image", help="Report nearest caller sites in this image UUID")
    args = parser.parse_args()
    try:
        report = analyze(args.toc, args.samples, args.caller_image)
    except (ValueError, OSError, ET.ParseError) as error:
        parser.exit(2, f"cpu-profile: {error}\n")
    print(json.dumps(report, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
