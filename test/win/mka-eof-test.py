"""Replay companion MKA stop orders from an MSVC x64 developer prompt.

Run python test/win/mka-eof-test.py <work-directory> [path/to/obs-ffmpeg-mux.c].
The optional source lets the same assertions run against an older revision.
"""
from pathlib import Path
import re
import subprocess
import sys


def extract(source, name):
    pattern = rf"^(?:static )?(?:inline )?(?:void|bool) {name}\([^;]+?\)\n\{{.*?^}}"
    matches = re.findall(pattern, source, re.MULTILINE | re.DOTALL)
    if len(matches) != 1:
        raise ValueError(f"{name} extraction count: {len(matches)}")
    return matches[0]


def main(work, mux):
    work.mkdir(parents=True, exist_ok=True)
    source = mux.read_text(encoding="utf-8")
    names = ("capturing", "active", "stopping", "vg_bind_cut", "ffmpeg_mux_stop", "vg_mka_eof")
    routines = "\n".join(extract(source, name) for name in names)
    (work / "mka-eof.inc").write_text(routines, encoding="utf-8")
    test = Path(__file__).with_suffix(".c").resolve()
    exe = work / "mka-eof-test.exe"
    subprocess.run(["cl", "/nologo", "/std:c17", "/W4", "/WX", "/O2", "/utf-8", f"/I{work}",
                    test, f"/Fe:{exe}"], cwd=work, check=True)
    return subprocess.run([exe], cwd=work, timeout=10).returncode


if __name__ == "__main__":
    default = Path(__file__).resolve().parents[2] / "plugins/obs-ffmpeg/obs-ffmpeg-mux.c"
    sys.exit(main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]) if len(sys.argv) > 2 else default))
