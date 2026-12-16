import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True)
parser.add_argument("--zig", action="store_true")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
output = root / "build/xtc_parser"
output.mkdir(parents=True, exist_ok=True)
exe = output / "XtcParserTest.exe"
command = [args.compiler] + (["c++"] if args.zig else [])
command += ["-std=c++20", "-Wall", "-Wextra", "-Werror"]
command += ["-I" + str(root / path) for path in ["test/xtc_parser/stubs", "lib/Xtc/Xtc"]]
command += [str(root / path) for path in [
    "test/xtc_parser/XtcParserTest.cpp", "lib/Xtc/Xtc/XtcParser.cpp"]]
subprocess.run(command + ["-o", str(exe)], check=True)
subprocess.run([str(exe)], check=True)
