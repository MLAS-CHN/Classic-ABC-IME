"""Run a focused Windows integration probe against the current output/ build.

Use a VS developer shell matching --arch. The appcontainer mode creates and
removes a unique capability-free test profile for the duration of the probe.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import uuid

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["appcontainer", "tsf", "imm"])
    parser.add_argument("--arch", choices=["x64", "Win32"], default="x64")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        probe = work / "probe"
        probe.mkdir()
        exe = probe / "host_smoke.exe"
        subprocess.run(["cl", "/nologo", "/EHsc", "/MT", "/std:c++17",
                        str(ROOT / "test/host_smoke.cpp"), "/Fe:" + str(exe)], cwd=work, check=True)
        data = work / "data"
        data.mkdir()
        for name, row in {"pinyin_map": "a A", "char_freq": "a A 0 1", "user_dict": "a,a AA 0 1"}.items():
            (data / (name + ".txt")).write_text(row + "\n", encoding="utf-8")
        env = dict(os.environ, CLASSICABC_DATA_DIR=str(data), LOCALAPPDATA=str(work / "local"),
                   CLASSICABC_TEST_CONTAINER="ClassicABC.Test." + uuid.uuid4().hex)
        out = ROOT / "output"
        with subprocess.Popen([out / ("ClassicABCDict" + args.arch + ".exe"), data],
                              cwd=work, env=env, text=True, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE) as service:
            try:
                ready = service.stdout.readline().strip()
                if "Ready." not in ready:
                    raise RuntimeError("Dictionary service startup failed")
                if args.mode == "appcontainer":
                    sid = subprocess.check_output([exe, "sid"], env=env, text=True).strip()
                    subprocess.run(["icacls", str(probe), "/grant", "*" + sid + ":(OI)(CI)(RX)"], check=True)
                    command = [exe, "container", ready.split()[-1]]
                else:
                    stem = "abcimex64" if args.arch == "x64" else "abcime"
                    command = [exe, args.mode, out / (stem + (".dll" if args.mode == "tsf" else ".ime"))]
                try:
                    result = subprocess.run(command, cwd=work, env=env, timeout=30)
                except subprocess.TimeoutExpired:
                    raise SystemExit(f"{args.mode} ({args.arch}) probe timed out after 30 seconds")
                if result.returncode:
                    print(f"{args.mode} ({args.arch}) probe failed, exit code {result.returncode}", flush=True)
                    return result.returncode
            finally:
                service.communicate("\n", timeout=10)


if __name__ == "__main__":
    raise SystemExit(main())
