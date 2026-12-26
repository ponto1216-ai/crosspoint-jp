import argparse
from pathlib import Path
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument("--compiler", required=True)
args = p.parse_args()
root = Path(__file__).resolve().parents[1]
compiler_cmd = [args.compiler, "c++"] if Path(args.compiler).stem.lower() == "zig" else [args.compiler]
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / "ui_font_fallback.exe"
    subprocess.run(
        compiler_cmd
        + [
            "-std=c++17",
            "-I" + str(root / "test/ui_font_fallback/stubs"),
            "-I" + str(root / "lib/GfxRenderer"),
            str(root / "test/ui_font_fallback/UiFontFallbackTest.cpp"),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
