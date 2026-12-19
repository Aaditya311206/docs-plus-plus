"""Build the three applications and common-code tests, without Python packages."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default=os.environ.get("CC", "gcc"))
    parser.add_argument("--sanitize", action="store_true", help="Linux/macOS: ASan + UBSan")
    args = parser.parse_args()
    compiler = shutil.which(args.cc)
    if not compiler:
        parser.error(f"C compiler not found: {args.cc}")
    output = ROOT / "bin"
    output.mkdir(exist_ok=True)
    flags = ["-std=c17", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-g", "-O1", "-pthread"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    libraries = ["-lws2_32", "-lbcrypt"] if os.name == "nt" else []
    for name in ("nameserver", "storage", "client", "common_tests"):
        target = output / (name + (".exe" if os.name == "nt" else ""))
        source = ROOT / ("tests" if name == "common_tests" else "src") / f"{name}.c"
        extra = [str(ROOT / "src" / "isolated_exec.c")] if name == "nameserver" else []
        subprocess.run([compiler, *flags, str(ROOT / "src" / "common.c"), *extra, str(source), "-o", str(target), *libraries], check=True)
        print(f"Built {target}")
    if os.name == "nt":
        # Keep the deliverable runnable without adding MSYS2 to PATH.
        runtime = Path(compiler).parent / "libwinpthread-1.dll"
        if runtime.exists():
            shutil.copy2(runtime, output / runtime.name)

if __name__ == "__main__":
    main()
