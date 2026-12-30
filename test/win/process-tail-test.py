"""Replay both mixer revisions offline from an MSVC x64 developer prompt."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BASE = "1b0bfc428c581d7f93d18de180de148fc50bf541"


def source(name, old):
    if old:
        return subprocess.check_output(
            ["git", "-C", ROOT, "show", f"{BASE}:libobs/{name}"], text=True, encoding="utf-8")
    return (ROOT / "libobs" / name).read_text(encoding="utf-8")


def extract(text, name):
    parts = re.findall(rf"^static (?:inline )?(?:void|bool|size_t) {name}\(.*?^}}", text, re.MULTILINE | re.DOTALL)
    if len(parts) != 1:
        raise ValueError(f"{name} extraction count: {len(parts)}")
    return parts[0]


def replay(out, old):
    audio = source("obs-audio.c", old)
    src = source("obs-source.c", old)
    internal = source("obs-internal.h", old)
    structs = internal[internal.index("#define VG_PCM_MAX_DISCARDS"):internal.index("struct obs_source {")]
    (out / "observations.h").write_text(structs, encoding="utf-8")
    routines = [
        extract(audio, "convert_time_to_frames"),
        extract(audio, "mix_audio"),
        extract(audio, "observe_pcm_discard" if old else "observe_pcm_span"),
        extract(audio, "discard_if_stopped"),
        "#define MAX_AUDIO_SIZE (AUDIO_OUTPUT_FRAMES * sizeof(float))",
        extract(audio, "discard_audio"),
        extract(audio, "audio_buffer_insufficient"),
        extract(src, "process_audio_source_tick"),
    ]
    if not old:
        routines.append(extract(src, "process_audio_end"))
    (out / "mixer.h").write_text("\n".join(routines), encoding="utf-8")
    name = "before" if old else "after"
    subprocess.run(["cl", "/nologo", "/O2", "/std:c17", f"/DBASELINE={int(old)}", f"/I{out}",
                    f"/I{ROOT / 'libobs'}", Path(__file__).with_suffix(".c").resolve(), f"/Fe{name}.exe"],
                   cwd=out, check=True)
    subprocess.run([out / (name + ".exe")], cwd=out, check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="vg-process-tail-") as directory:
        for original in (True, False):
            replay(Path(directory), original)
