"""MSVC x64. Supply a fork source tree, configured fork build and fresh output.
Usage: python process-reopen-test.py <fork> <build> <obs-deps-include> <runtime-bin> <output>
The harness is kept next to this script so the same test can exercise both revisions.
"""
from pathlib import Path
import os
import re
import subprocess
import sys

fork, build, deps, runtime, work = (Path(arg).resolve() for arg in sys.argv[1:])
work.mkdir(parents=True)
lib = fork / 'libobs'
audio = (lib / 'obs-audio.c').read_text(encoding='utf-8')
source = (lib / 'obs-source.c').read_text(encoding='utf-8')
output = (lib / 'obs-output.c').read_text(encoding='utf-8')
encoder = (lib / 'obs-encoder.c').read_text(encoding='utf-8')


def section(text, start, end):
    return text[text.index(start):text.index(end, text.index(start))]


def routine(text, name):
    match = re.search(r'^(?:static )?(?:inline )?(?:void|bool|size_t|uint64_t|uint32_t) ' + name +
                      r'\([^;]+?\)\n\{', text, re.M)
    if not match:
        raise ValueError(f'Native audio replay could not locate {name}')
    return text[match.start():text.index('\n}', match.end()) + 3]


code = routine(source, 'process_audio_end')
code += section(source, 'static inline uint64_t conv_frames_to_time', 'enum convert_type {')
code += routine(source, 'process_audio_source_tick') + routine(source, 'obs_source_audio_render')
code += section(audio, 'struct ts_info {', 'static void push_audio_tree(')
code += section(audio, 'static inline size_t convert_time_to_frames', 'static inline bool audio_buffering_maxed')
code += routine(audio, 'vg_hold_window')
(work / 'reopen.inc').write_text(code, encoding='utf-8', newline='\n')
dispatch = ('vg_after_file_cut', 'vg_file_ready', 'vg_file_send', 'has_higher_opposing_ts',
            'count_streamable_frames', 'vg_finalizing', 'vg_next', 'send_interleaved', 'vg_dispatch_task',
            'flag_video', 'vg_join_interleave')
(work / 'interleave.inc').write_text(''.join(routine(output, name) for name in dispatch),
                                    encoding='utf-8', newline='\n')
(work / 'full-stop.inc').write_text(routine(encoder, 'full_stop'), encoding='utf-8', newline='\n')
(work / 'encoder-eof.inc').write_text(routine(encoder, 'send_audio_frames') + routine(encoder, 'vg_encoder_eof'),
                                     encoding='utf-8', newline='\n')
headers = [lib, build/'libobs', build/'config', fork/'deps/libcaption', fork/'deps/w32-pthreads', deps, work]
exe = work/'reopen.exe'
command = ['cl', '/nologo', '/std:c17', '/O2', '/MD', '/utf-8', '/DWIN32', '/D_WINDOWS', '/DNOMINMAX',
           '/DENABLE_HEVC', '/D_CRT_SECURE_NO_WARNINGS', '/Zc:preprocessor', *['/I'+str(p) for p in headers],
           Path(__file__).with_suffix('.c').resolve(), Path(__file__).with_name('audio-interleave-test.c').resolve(),
           Path(__file__).with_name('audio-encoder-eof-test.c').resolve(), build/'libobs/RelWithDebInfo/obs.lib',
           build/'deps/w32-pthreads/RelWithDebInfo/w32-pthreads.lib', '/Fe:'+str(exe)]
subprocess.run(command, cwd=work, check=True)
env = dict(os.environ, PATH=str(runtime)+os.pathsep+os.environ['PATH'])
result = subprocess.run([exe], cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
(work/'result.txt').write_bytes(result.stdout)
print(result.stdout.decode(errors='replace'))
if result.returncode == 0:
    subprocess.run([sys.executable, '-B', Path(__file__).with_name('mka-eof-test.py'), work/'mka',
                    fork/'plugins/obs-ffmpeg/obs-ffmpeg-mux.c'], check=True)
sys.exit(result.returncode)
