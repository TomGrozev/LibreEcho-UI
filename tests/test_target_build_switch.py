#!/usr/bin/env python3
"""A TARGET switch must not reuse objects built for the previous target.

TARGET changes both the source lists and the -DLE_*_TARGET macros the shared
daemons compile with, while the host objects keep the same build/ paths.  This
drives the public make interface in a scratch build tree and checks that a
common daemon object is rebuilt whenever the target selection changes and is
left alone when it does not.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TARGETS = ROOT / "src" / "adapter" / "targets"
COMMON_OBJECTS = ("adapter/audiod.o", "adapter/networkd.o")


def run_make(build, target, target_dir, objects):
    args = [
        "make", "--no-print-directory", "-s",
        *objects,
        f"BUILD={build}",
        f"TARGET={target}",
        f"TARGET_SOURCE_DIR={target_dir}",
        "SOURCE_COMMIT=fixture",
        "SOURCE_DIRTY=0",
        "SOURCE_DIGEST=fixture",
    ]
    result = subprocess.run(args, cwd=ROOT, text=True, capture_output=True,
                            timeout=120)
    if result.returncode != 0:
        raise AssertionError(f"make failed: {' '.join(args)}\n"
                             f"{result.stdout}{result.stderr}")
    return result


def mtimes(build, objects):
    return {name: (build / name).stat().st_mtime_ns for name in objects}


def main():
    (ROOT / "build").mkdir(exist_ok=True)
    build = Path(tempfile.mkdtemp(dir=ROOT / "build", prefix="target-switch-"))
    target_name = f".target-switch-{os.getpid()}"
    target_dir = TARGETS / target_name
    objects = [f"{build}/{name}" for name in COMMON_OBJECTS]
    target_object = build / "adapter" / "targets" / target_name / "audiod.o"
    selected_objects = objects + [str(target_object)]
    try:
        target_dir.mkdir(parents=True)
        (target_dir / "audiod.c").write_text(
            "/* Fixture target: only its presence selects the hook code. */\n"
            "int target_switch_test_marker;\n",
            encoding="utf-8")

        radar = "src/adapter/targets/radar_puffin"
        selected = f"src/adapter/targets/{target_name}"

        run_make(build, "radar_puffin", radar, objects)
        before = mtimes(build, COMMON_OBJECTS)

        run_make(build, "switch-test", selected, selected_objects)
        switched = mtimes(build, COMMON_OBJECTS)
        for name, stamp in switched.items():
            if stamp <= before[name]:
                raise AssertionError(
                    f"{name} was reused after switching TARGET")
        if not target_object.exists():
            raise AssertionError(
                "the selected target's object was not built")

        run_make(build, "switch-test", selected, selected_objects)
        unchanged = mtimes(build, COMMON_OBJECTS)
        if unchanged != switched:
            raise AssertionError(
                "an unchanged TARGET rebuild a common object")

        run_make(build, "radar_puffin", radar, objects)
        restored = mtimes(build, COMMON_OBJECTS)
        for name, stamp in restored.items():
            if stamp <= unchanged[name]:
                raise AssertionError(
                    f"{name} was reused after switching back to the default")
    finally:
        shutil.rmtree(target_dir, ignore_errors=True)
        try:
            TARGETS.rmdir()
        except OSError:
            pass
        shutil.rmtree(build, ignore_errors=True)

    print("target build switch: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
