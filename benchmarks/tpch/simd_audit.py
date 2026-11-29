"""Audit real x86 AVX2 and ARM64 NEON SIMD emission, portability, and parity."""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import platform
import re
import shutil
import subprocess

AVX2_REGISTER_RE = re.compile(r"\b[yz]mm\d+\b")
NEON_INSN_RE = re.compile(
    r"\b(?:cmeq|cmgt|cmge|cmhi|cmhs|addv|uaddlv|tbl|tbx|ld1|st1|zip1|zip2|uzp1|uzp2|bic|orr|and|eor)\s+v\d+\."
)

# Files that legitimately use baseline NEON or AVX2 dispatch pairs.
# Every *_avx2.cc in src/ must have a paired NEON implementation in src/.
NEON_SOURCE_MARKERS = ("<arm_neon.h>", "__aarch64__")


@dataclass(frozen=True)
class SimdAuditReport:
    ok: bool
    platform_arch: str
    avx2_objects: dict[str, int]
    baseline_leaks: dict[str, int]
    symmetry_gaps: list[str]
    neon_objects: dict[str, int]
    errors: list[str]


def _disassemble(obj_path: Path) -> str:
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64") and platform.system() == "Darwin":
        cmd = ["otool", "-tV", str(obj_path)]
    else:
        objdump = shutil.which("objdump")
        if not objdump:
            raise FileNotFoundError("objdump not found in PATH")
        cmd = [objdump, "-d", str(obj_path)]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=True)
    return proc.stdout


def audit_source_symmetry(repo_root: Path) -> tuple[list[str], list[str]]:
    """Check that every *_avx2.cc kernel family in src/ has a matching ARM64 NEON path."""
    src_dir = repo_root / "src"
    gaps: list[str] = []
    errors: list[str] = []
    avx2_files = sorted(src_dir.rglob("*_avx2.cc"))
    if not avx2_files:
        errors.append("no *_avx2.cc files found in src/")
        return gaps, errors

    # Known pairs where the NEON implementation lives in the paired dispatcher TU
    # (e.g. selection_avx2.cc -> kernels.cc, masked_projection_avx2.cc -> masked_projection.cc).
    explicit_pairs = {
        "selection_avx2.cc": [src_dir / "kernels.cc", src_dir / "selection_neon.cc"],
    }

    for avx2_file in avx2_files:
        stem = avx2_file.name.removesuffix("_avx2.cc")
        candidates = explicit_pairs.get(
            avx2_file.name,
            [
                avx2_file.with_name(f"{stem}_neon.cc"),
                avx2_file.with_name(f"{stem}.cc"),
                avx2_file.with_name(f"{stem}.h"),
            ],
        )
        found_neon = False
        for candidate in candidates:
            if candidate.exists():
                text = candidate.read_text(encoding="utf-8", errors="ignore")
                if all(marker in text for marker in NEON_SOURCE_MARKERS):
                    found_neon = True
                    break
        if not found_neon:
            rel = avx2_file.relative_to(repo_root).as_posix()
            gaps.append(
                f"{rel}: missing paired ARM64 NEON implementation (<arm_neon.h> + __aarch64__)"
            )
    return gaps, errors


def audit_build_simd(repo_root: Path, build_dir: Path | None) -> SimdAuditReport:
    arch = platform.machine().lower()
    gaps, errors = audit_source_symmetry(repo_root)
    avx2_objects: dict[str, int] = {}
    baseline_leaks: dict[str, int] = {}
    neon_objects: dict[str, int] = {}

    if build_dir is not None:
        core_obj_dir = build_dir / "CMakeFiles" / "quixote_core.dir" / "src"
        if not core_obj_dir.exists():
            errors.append(f"core object directory not found: {core_obj_dir}")
        else:
            objects = sorted(core_obj_dir.rglob("*.o"))
            if not objects:
                errors.append(f"no object files found in {core_obj_dir}")
            for obj in objects:
                rel = obj.relative_to(core_obj_dir).as_posix()
                asm = _disassemble(obj)
                if arch in ("x86_64", "amd64"):
                    ymm_hits = len(AVX2_REGISTER_RE.findall(asm))
                    if rel.endswith("_avx2.cc.o"):
                        avx2_objects[rel] = ymm_hits
                        if ymm_hits == 0:
                            errors.append(f"{rel}: expected AVX2 ymm instructions, found 0")
                    else:
                        if ymm_hits > 0:
                            baseline_leaks[rel] = ymm_hits
                            errors.append(
                                f"{rel}: baseline object contains {ymm_hits} AVX2 ymm references "
                                "(violates portable x86-64 baseline)"
                            )
                elif arch in ("aarch64", "arm64"):
                    neon_hits = len(NEON_INSN_RE.findall(asm))
                    if neon_hits > 0:
                        neon_objects[rel] = neon_hits

            if arch in ("x86_64", "amd64") and not avx2_objects:
                errors.append("no *_avx2.cc.o objects compiled in quixote_core")
            if arch in ("aarch64", "arm64") and not neon_objects:
                errors.append("no NEON vector instructions detected in quixote_core objects")

    ok = not gaps and not errors
    return SimdAuditReport(
        ok=ok,
        platform_arch=arch,
        avx2_objects=avx2_objects,
        baseline_leaks=baseline_leaks,
        symmetry_gaps=gaps,
        neon_objects=neon_objects,
        errors=errors,
    )
