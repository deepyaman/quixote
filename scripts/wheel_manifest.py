"""Validate the eight repaired candidates and their source/execution identities."""
import argparse
from email.parser import BytesParser
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tarfile
import tomllib
import xml.etree.ElementTree as ET
import zipfile


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def artifact_directory(root, wheel):
    abi = wheel.name.split("-")[-3]
    platform = "darwin" if "macosx" in wheel.name else "linux"
    return root / f"{abi}-{platform}"


def capture_artifacts(root, wheel, build, *, outcome, module_path=None,
                      checks_path=None, error=None):
    directory = artifact_directory(root, wheel)
    if outcome == "built":
        directory = directory.with_name(directory.name + "-built")
    if outcome in {"running", "built"}:
        directory.mkdir(parents=True, mode=0o775)
        # Linux runs as root with the host's group; the host must be able to clean up.
        directory.chmod(0o775)
        shutil.copy2(wheel, directory / wheel.name)
    else:
        require((directory / wheel.name).is_file()
                and digest(directory / wheel.name) == digest(wheel), "captured wheel differs")
    reports = {}
    for source in [build / "CMakeCache.txt", build / "build.ninja",
                   build / "CMakeFiles/rules.ninja", checks_path or Path("checks.xml")]:
        if source.is_file():
            shutil.copy2(source, directory / source.name)
            reports[source.name] = digest(directory / source.name)
    module = None
    if module_path is not None:
        shutil.copy2(module_path, directory / module_path.name)
        module = dict(name=module_path.name, sha256=digest(module_path))
    if outcome == "passed":
        require(set(reports) == {"CMakeCache.txt", "build.ninja", "rules.ninja", "checks.xml"}
                and module is not None, "passed check is missing artifacts")
    result = dict(outcome=outcome, python=sys.version,
                  wheel=dict(name=wheel.name, sha256=digest(wheel)),
                  module=module, reports=reports, error=error)
    temporary = directory / "artifact.json.tmp"
    temporary.write_text(json.dumps(result, indent=2) + "\n")
    temporary.replace(directory / "artifact.json")
    return directory


# Match pytest's skip markers, including both worker counts for Linux I/O accounting.
MACOS_SKIPS = {
    ("test_paths", "test_pathlike_surrogateescaped_filename", "Linux filesystem byte-name support"),
    ("test_parquet", "test_grouped_semi_join_reads_shared_columns_once[1]", "Linux read accounting"),
    ("test_parquet", "test_grouped_semi_join_reads_shared_columns_once[4]", "Linux read accounting"),
}


def validate_checks(path, *, macos):
    suites = ET.parse(path).getroot().findall("testsuite")
    require(len(suites) == 1, "expected one JUnit suite")
    suite, = suites
    counts = {key: int(suite.attrib[key]) for key in ["tests", "errors", "failures", "skipped"]}
    skips = [(case.get("classname", "").rsplit(".", 1)[-1], case.get("name"), skip.get("message"))
             for case in suite.findall("testcase") for skip in case.findall("skipped")]
    expected = MACOS_SKIPS if macos else set()
    require(counts["failures"] == counts["errors"] == 0 and counts["tests"] > counts["skipped"],
            "JUnit contains failed checks or no passing tests")
    require(counts["skipped"] == len(skips) == len(expected) and set(skips) == expected,
            f"unexpected JUnit skips: {skips}")
    return counts


def validate_artifacts(wheel, module_name, module_hash):
    directory = artifact_directory(wheel.parent / "evidence", wheel)
    require((directory / "artifact.json").is_file(), "missing wheel artifacts")
    record = json.loads((directory / "artifact.json").read_text())
    require(record["outcome"] == "passed"
            and record["wheel"] == dict(name=wheel.name, sha256=digest(wheel))
            and record["module"] == dict(name=module_name, sha256=module_hash),
            "artifact image identity or outcome differs")
    require(set(record["reports"]) == {"CMakeCache.txt", "build.ninja", "rules.ninja", "checks.xml"},
            "incomplete wheel reports")
    for name, expected in record["reports"].items():
        require((directory / name).is_file() and digest(directory / name) == expected,
                f"wheel report differs: {name}")
    counts = validate_checks(directory / "checks.xml", macos="macosx" in wheel.name)
    return directory, record, counts


def retire_images(output):
    records = sorted((output / "evidence").glob("*/artifact.json"))
    require(records, "no wheel artifacts to retire")
    images = []
    tested = {}
    for path in records:
        record = json.loads(path.read_text())
        if record["outcome"] == "built":
            continue
        name = record["wheel"]["name"]
        require(Path(name).name == name, "invalid captured wheel name")
        wheel = output / name
        require(wheel.is_file() and digest(wheel) == record["wheel"]["sha256"],
                "canonical wheel differs")
        with zipfile.ZipFile(wheel) as archive:
            native, = [n for n in archive.namelist() if n.startswith("quixote/_native.") and n.endswith(".so")]
            module_hash = hashlib.sha256(archive.read(native)).hexdigest()
        directory, record, _ = validate_artifacts(wheel, Path(native).name, module_hash)
        tested[directory.name] = (wheel, module_hash)
        for name, expected in [(wheel.name, record["wheel"]["sha256"]),
                               (Path(native).name, module_hash)]:
            image = directory / name
            require(image.is_file() and digest(image) == expected, "captured image differs")
            images.append(image)
    require(tested, "no successful wheel checks to retire")
    for path in records:
        record = json.loads(path.read_text())
        if record["outcome"] != "built":
            continue
        require(path.parent.name.removesuffix("-built") in tested, "built image has no successful check")
        canonical, expected_hash = tested[path.parent.name.removesuffix("-built")]
        image = path.parent / record["wheel"]["name"]
        require(image.parent == path.parent and image.is_file()
                and digest(image) == record["wheel"]["sha256"], "built wheel differs")
        with zipfile.ZipFile(image) as archive:
            native, = [n for n in archive.namelist() if n.startswith("quixote/_native.") and n.endswith(".so")]
            raw_hash = hashlib.sha256(archive.read(native)).hexdigest()
        if raw_hash == expected_hash:
            record["canonical_module"] = dict(wheel=canonical.name, member=native, sha256=raw_hash)
            temporary = path.with_suffix(".json.tmp")
            temporary.write_text(json.dumps(record, indent=2) + "\n")
            temporary.replace(path)
            images.append(image)
    # Validate the entire host matrix before retiring any image; failures keep all images.
    for image in images:
        image.unlink()


def write_manifest(source, artifacts, output):
    from packaging.utils import canonicalize_name, parse_wheel_filename
    from packaging.version import Version
    source_hash = hashlib.sha256(source.read_bytes()).hexdigest()
    with tarfile.open(source) as archive:
        metadata, = [m for m in archive.getmembers() if Path(m.name).parts[1:] == ("pyproject.toml",)]
        project = tomllib.loads(archive.extractfile(metadata).read().decode())["project"]
    version = Version(project["version"])
    expected = {(f"cp3{minor}", platform) for minor in range(11, 15)
                for platform in ("manylinux_2_28_x86_64", "macosx_15_0_arm64")}
    wheels = sorted(p for p in artifacts.rglob("*.whl") if "evidence" not in p.relative_to(artifacts).parts)
    require(len(wheels) == len(expected), "expected exactly eight wheels")
    sources, receipts = [], []
    for log in sorted(artifacts.rglob("*.log")):
        for line in log.read_text().splitlines():
            if line.startswith("QUIXOTE_WHEEL_SOURCE "):
                sources.append(json.loads(line.split(" ", 1)[1]))
            elif line.startswith("QUIXOTE_WHEEL_INTEROP_OK "):
                receipts.append(json.loads(line.split(" ", 1)[1]))
    require(len(sources) == 2 and all(row == dict(name=source.name, sha256=source_hash)
                                     for row in sources), "source identities do not match")
    by_hash = {row["module_sha256"]: row for row in receipts}
    require(len(receipts) == len(by_hash) == 8, "expected eight distinct execution receipts")
    cells = []
    for wheel in wheels:
        name, wheel_version, _, tags = parse_wheel_filename(wheel.name)
        require(name == canonicalize_name(project["name"]) and wheel_version == version,
                f"wheel name/version mismatch: {wheel.name}")
        matching = {(tag.abi, tag.platform) for tag in tags} & expected
        require(len(matching) == 1, f"unexpected wheel tags: {wheel.name}")
        cell, = matching
        expected.remove(cell)
        abi, platform = cell
        require(all(tag.interpreter == tag.abi == abi for tag in tags), "unexpected interpreter ABI")
        allowed = {platform} | ({"manylinux_2_27_x86_64"} if platform.startswith("manylinux") else set())
        require(all(tag.platform in allowed for tag in tags), "unexpected platform tag")
        with zipfile.ZipFile(wheel) as archive:
            names = archive.namelist()
            native = [name for name in names if name.startswith("quixote/_native.") and name.endswith(".so")]
            require(len(native) == 1, "expected exactly one native engine module")
            module_hash = hashlib.sha256(archive.read(native[0])).hexdigest()
            require(module_hash in by_hash, "wheel payload does not match an execution receipt")
            receipt = by_hash.pop(module_hash)
            require(Version(receipt["version"]) == version, "native version mismatch")
            runtime = "cp" + receipt["python"].split()[0].rsplit(".", 1)[0].replace(".", "")
            require(runtime == abi, "receipt interpreter mismatch")
            _, _, checks = validate_artifacts(wheel, Path(native[0]).name, module_hash)
            require(checks == receipt["checks"], "JUnit and execution receipt differ")
            info, = [name for name in names if name.endswith(".dist-info/METADATA")]
            metadata = BytesParser().parsebytes(archive.read(info))
            require(canonicalize_name(metadata.get("Name", "")) == name
                    and Version(metadata["Version"]) == version
                    and metadata["Requires-Python"] == project["requires-python"]
                    and not metadata.get_all("Requires-Dist"), "wheel metadata mismatch")
            wheel_info = BytesParser().parsebytes(archive.read(str(Path(info).parent / "WHEEL")))
            require(set(wheel_info.get_all("Tag", [])) == {str(tag) for tag in tags},
                    "filename and WHEEL tags disagree")
            driver = "libquixote_adbc.dylib" if platform.startswith("macosx") else "libquixote_adbc.so"
            required = {"quixote/__init__.pyi", "quixote/py.typed", "quixote/" + driver}
            required.update("quixote/licenses/" + name for name in [
                "adbc-LICENSE.txt", "adbc-NOTICE.txt", "arrow-LICENSE.txt",
                "arrow-NOTICE.txt", "nanoarrow-LICENSE.txt", "nanoarrow-NOTICE.txt", "nanobind.txt",
                "thrift-LICENSE.txt", "thrift-NOTICE.txt", "unicode-LICENSE.txt", "zstd-LICENSE.txt"])
            required.update(str(Path(info).parent / "licenses" / name) for name in ["LICENSE", "NOTICE"])
            require(required <= set(names), "wheel is missing stubs/notices")
        cells.append(dict(abi=abi, platform=platform, wheel=wheel.name,
                          sha256=hashlib.sha256(wheel.read_bytes()).hexdigest(),
                          module_sha256=module_hash, checks=checks))
    require(not expected and not by_hash, "incomplete wheel/receipt matrix")
    result = dict(source=dict(name=source.name, sha256=source_hash), version=str(version), cells=cells)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("x") as stream:
        json.dump(result, stream, indent=2)
        stream.write("\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source", type=Path)
    mode.add_argument("--capture-built", type=Path)
    parser.add_argument("--artifacts", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--build-dir", type=Path)
    args = parser.parse_args()
    try:
        if args.capture_built:
            if args.build_dir is None:
                parser.error("--capture-built requires --build-dir")
            capture_artifacts(args.artifacts, args.capture_built, args.build_dir, outcome="built")
        else:
            if args.output is None:
                parser.error("--source requires --output")
            write_manifest(args.source, args.artifacts, args.output)
    except ValueError as error:
        parser.error(str(error))
