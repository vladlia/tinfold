#!/usr/bin/env python3
"""Cross-worktree immutable content-addressed artifact cache.

Only immutable, verified artifacts live here:
  - seed/<key>/tinfold
  - compilers/<key>/{stage1.ll,stage2,stage2.ll,release2,release2.ll,[*.dSYM],manifest.json}
  - tools/<key>/{bin,[bin.ll],[bin.dSYM],manifest.json}
  - steps/<key>/{stamp,manifest.json}
  - caches/<key>/{data,manifest.json}
  - eval-reuse/<key>/{[passed],[programs/...],manifest.json}

All publications are atomic (temp dir on same filesystem + manifest + rename).
All fetches verify SHA-256 digests and required keys, and materialize via CoW clone/copy.
"""

from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import secrets
import shutil
import subprocess
import sys
import time

SCHEMA_VERSION = 1
MACOS = platform.system() == "Darwin"
LINUX = platform.system() == "Linux"


def file_sha256(path: Path) -> str:
    h = sha256()
    with path.open("rb") as f:
        while chunk := f.read(65536):
            h.update(chunk)
    return h.hexdigest()


def copy_materialize(src: Path, dst: Path):
    """Materialize src -> dst via CoW clone/copy (never hardlinks into mutable paths)."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.parent / f".{dst.name}.{os.getpid()}.{secrets.token_hex(4)}.tmp"
    if tmp.is_dir() and not tmp.is_symlink():
        shutil.rmtree(tmp)
    elif tmp.exists() or tmp.is_symlink():
        tmp.unlink()
    if src.is_dir():
        cp_cmd = ["/bin/cp", "-Rc", str(src), str(tmp)] if MACOS else (["cp", "-a", "--reflink=auto", str(src), str(tmp)] if LINUX else None)
        if cp_cmd is None or subprocess.run(cp_cmd, capture_output=True).returncode != 0:
            shutil.copytree(src, tmp)
    else:
        cp_cmd = ["/bin/cp", "-pc", str(src), str(tmp)] if MACOS else (["cp", "-p", "--reflink=auto", str(src), str(tmp)] if LINUX else None)
        if cp_cmd is None or subprocess.run(cp_cmd, capture_output=True).returncode != 0:
            shutil.copy2(src, tmp)
    if dst.is_dir() and not dst.is_symlink():
        shutil.rmtree(dst)
    os.replace(tmp, dst)


def verify_entry(entry_dir: Path, required_keys: tuple[str, ...] = ()) -> dict | None:
    manifest_path = entry_dir / "manifest.json"
    if not manifest_path.is_file():
        return None
    try:
        manifest = json.loads(manifest_path.read_text())
    except (OSError, json.JSONDecodeError, UnicodeDecodeError):
        return None
    if manifest.get("schema") != SCHEMA_VERSION:
        return None
    files = manifest.get("files", {})
    if not files:
        return None
    for req in required_keys:
        if req not in files:
            return None
    for rel, expected in files.items():
        p = entry_dir / rel
        if not p.is_file():
            return None
        if file_sha256(p) != expected:
            return None
    return manifest


def publish_files(entry_dir: Path, mapping: dict[str, Path], required_keys: tuple[str, ...] = ()) -> bool:
    """Atomically publish mapping {rel_in_entry: src_path} into entry_dir."""
    if verify_entry(entry_dir, required_keys) is not None:
        return True
    entry_dir.parent.mkdir(parents=True, exist_ok=True)
    partial = entry_dir.parent / f"{entry_dir.name}.{os.getpid()}.{time.time_ns()}.{secrets.token_hex(4)}.partial"
    try:
        partial.mkdir(parents=True, exist_ok=False)
        digests = {}
        for rel, src in sorted(mapping.items()):
            if not src.exists():
                shutil.rmtree(partial, ignore_errors=True)
                return False
            dst = partial / rel
            if src.is_dir():
                for child in sorted(p for p in src.rglob("*") if p.is_file()):
                    child_rel = f"{rel}/{child.relative_to(src).as_posix()}"
                    copy_materialize(child, partial / child_rel)
                    digests[child_rel] = file_sha256(partial / child_rel)
            else:
                copy_materialize(src, dst)
                digests[rel] = file_sha256(dst)
        manifest = {"schema": SCHEMA_VERSION, "files": digests}
        (partial / "manifest.json").write_text(json.dumps(manifest, sort_keys=True) + "\n")
        try:
            os.rename(partial, entry_dir)
            return True
        except OSError:
            shutil.rmtree(partial, ignore_errors=True)
            return verify_entry(entry_dir, required_keys) is not None
    except OSError:
        shutil.rmtree(partial, ignore_errors=True)
        return False


def cmd_seed(action: str, cache_dir: Path, key: str, target: Path) -> int:
    entry = cache_dir / "seed" / key
    req = ("tinfold",)
    if action == "fetch":
        if verify_entry(entry, req) is None:
            return 1
        copy_materialize(entry / "tinfold", target)
        return 0
    if action == "publish":
        return 0 if publish_files(entry, {"tinfold": target}, req) else 1
    return 2


def cmd_compiler(action: str, cache_dir: Path, key: str, build_dir: Path) -> int:
    entry = cache_dir / "compilers" / key
    layout = {
        "stage1.ll": build_dir / "stage1/tinfold.ll",
        "stage2": build_dir / "stage2/tinfold",
        "stage2.ll": build_dir / "stage2/tinfold.ll",
        "release2": build_dir / "release2/tinfold",
        "release2.ll": build_dir / "release2/tinfold.ll",
    }
    optional_dsyms = {
        "stage2.dSYM": build_dir / "stage2/tinfold.dSYM",
        "release2.dSYM": build_dir / "release2/tinfold.dSYM",
    }
    req = tuple(layout.keys())
    if action == "fetch":
        if verify_entry(entry, req) is None:
            return 1
        for rel, dst in layout.items():
            copy_materialize(entry / rel, dst)
        for rel, dst in optional_dsyms.items():
            if (entry / rel).is_dir():
                copy_materialize(entry / rel, dst)
            elif dst.is_dir():
                shutil.rmtree(dst, ignore_errors=True)
        return 0
    if action == "publish":
        mapping = dict(layout)
        for rel, src in optional_dsyms.items():
            if src.is_dir():
                mapping[rel] = src
        return 0 if publish_files(entry, mapping, req) else 1
    return 2


def cmd_tool(action: str, cache_dir: Path, key: str, bin_path: Path) -> int:
    entry = cache_dir / "tools" / key
    req = ("bin",)
    if action == "fetch":
        if verify_entry(entry, req) is None:
            return 1
        copy_materialize(entry / "bin", bin_path)
        ll = entry / "bin.ll"
        if ll.is_file():
            copy_materialize(ll, Path(f"{bin_path}.ll"))
        dsym = entry / "bin.dSYM"
        dst_dsym = Path(f"{bin_path}.dSYM")
        if dsym.is_dir():
            copy_materialize(dsym, dst_dsym)
        elif dst_dsym.is_dir():
            shutil.rmtree(dst_dsym, ignore_errors=True)
        return 0
    if action == "publish":
        mapping = {"bin": bin_path}
        ll = Path(f"{bin_path}.ll")
        if ll.is_file():
            mapping["bin.ll"] = ll
        dsym = Path(f"{bin_path}.dSYM")
        if dsym.is_dir():
            mapping["bin.dSYM"] = dsym
        return 0 if publish_files(entry, mapping, req) else 1
    return 2


def cmd_step(action: str, cache_dir: Path, key: str, stamp_path: Path) -> int:
    if "__" not in key:
        return 2
    _name, expected = key.split("__", 1)
    if not expected:
        return 2
    entry = cache_dir / "steps" / key
    req = ("stamp",)
    if action == "fetch":
        if verify_entry(entry, req) is None:
            return 1
        try:
            if (entry / "stamp").read_text().strip() != expected:
                return 1
        except (OSError, UnicodeDecodeError):
            return 1
        copy_materialize(entry / "stamp", stamp_path)
        return 0
    if action == "publish":
        try:
            if not stamp_path.is_file() or stamp_path.read_text().strip() != expected:
                return 1
        except (OSError, UnicodeDecodeError):
            return 1
        return 0 if publish_files(entry, {"stamp": stamp_path}, req) else 1
    return 2


def cmd_cache(action: str, cache_dir: Path, key: str, data_path: Path) -> int:
    entry = cache_dir / "caches" / key
    req = ("data",)
    if action == "fetch":
        if verify_entry(entry, req) is None:
            return 1
        copy_materialize(entry / "data", data_path)
        return 0
    if action == "publish":
        return 0 if publish_files(entry, {"data": data_path}, req) else 1
    return 2


def touch_program_dirs(programs_dir: Path) -> None:
    """Refresh mtimes so eval-runner's 60-minute expiry does not prune freshly seeded dirs."""
    if not programs_dir.is_dir():
        return
    now = time.time()
    for p in (programs_dir, *programs_dir.glob("*"), *programs_dir.glob("*/*")):
        if p.is_dir():
            try:
                os.utime(p, (now, now))
            except OSError:
                pass


def cmd_eval_reuse(action: str, cache_dir: Path, key: str, target_dir: Path, active_gen: str | None = None) -> int:
    entry = cache_dir / "eval-reuse" / key
    if action == "fetch":
        marker = target_dir / ".env_key"
        try:
            if marker.is_file() and marker.read_text().strip() == key and (target_dir / "passed").is_file():
                return 0
        except (OSError, UnicodeDecodeError):
            pass
        manifest = verify_entry(entry)
        if manifest is None:
            return 1
        target_dir.mkdir(parents=True, exist_ok=True)
        passed = entry / "passed"
        if passed.is_file():
            copy_materialize(passed, target_dir / "passed")
        programs = entry / "programs"
        if programs.is_dir():
            copy_materialize(programs, target_dir / "programs")
            touch_program_dirs(target_dir / "programs")
        marker_tmp = target_dir / f".env_key.{os.getpid()}.{secrets.token_hex(4)}.tmp"
        marker_tmp.write_text(f"{key}\n")
        os.replace(marker_tmp, marker)
        return 0
    if action == "publish":
        mapping = {}
        if (target_dir / "passed").is_file():
            mapping["passed"] = target_dir / "passed"
        programs = target_dir / "programs"
        if programs.is_dir() and active_gen not in (None, "-"):
            gen_dir = programs / active_gen
            if gen_dir.is_dir():
                mapping[f"programs/{active_gen}"] = gen_dir
        elif programs.is_dir() and active_gen is None:
            mapping["programs"] = programs
        if not mapping:
            return 1
        return 0 if publish_files(entry, mapping) else 1
    return 2


def main():
    if len(sys.argv) not in (6, 7):
        sys.exit("usage: shared-cache.py <fetch|publish> <seed|compiler|tool|step|cache|eval-reuse> <cache_dir> <key> <target> [active_gen]")
    action, kind, cache_dir, key, target = sys.argv[1:6]
    active_gen = sys.argv[6] if len(sys.argv) == 7 else None
    cdir = Path(cache_dir)
    tpath = Path(target)
    if active_gen is not None and kind != "eval-reuse":
        sys.exit(2)
    if kind == "seed":
        sys.exit(cmd_seed(action, cdir, key, tpath))
    if kind == "compiler":
        sys.exit(cmd_compiler(action, cdir, key, tpath))
    if kind == "tool":
        sys.exit(cmd_tool(action, cdir, key, tpath))
    if kind == "step":
        sys.exit(cmd_step(action, cdir, key, tpath))
    if kind == "cache":
        sys.exit(cmd_cache(action, cdir, key, tpath))
    if kind == "eval-reuse":
        sys.exit(cmd_eval_reuse(action, cdir, key, tpath, active_gen))
    sys.exit(2)


if __name__ == "__main__":
    main()
