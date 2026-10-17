#!/usr/bin/env python3
"""Generate small synthetic Apple bridge inputs; no broadcast content is copied."""
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def generate():
    tool = shutil.which('ffmpeg')
    if not tool:
        raise RuntimeError('UNPERFORMED: fixture generator requires ffmpeg')
    output = ROOT / '.local/fixtures'
    output.mkdir(parents=True, exist_ok=True)
    base = output / 'avc-stereo.ts'
    if not base.is_file():
        raise RuntimeError('UNPERFORMED: C1 synthetic avc-stereo fixture is missing')
    commands = {
        'p3-audio-only': ['-i', base, '-map', '0:a:0', '-c', 'copy'],
        'p3-video-only': ['-i', base, '-map', '0:v:0', '-c', 'copy'],
        'p3-interlaced': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=60000/1001',
                          '-vf', 'tinterlace=mode=interleave_top', '-frames:v', '6',
                          '-c:v', 'mpeg2video', '-flags', '+ilme+ildct', '-field_order', 'tt'],
        'p3-full-range': ['-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=25',
                           '-frames:v', '6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p',
                           '-color_range', 'pc'],
    }
    commands['p3-colour'] = commands['p3-full-range'] + [
        '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709',
        '-vf', 'setsar=4/3,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709']
    commands['p4-services'] = ['-i', base, '-map', '0:v:0', '-map', '0:a:0', '-c', 'copy',
                                '-program', 'program_num=1:st=0', '-program', 'program_num=2:st=1']
    for name, arguments in commands.items():
        subprocess.run([str(x) for x in [tool, '-v', 'error', '-nostdin', '-y',
                         *arguments, '-f', 'mpegts', output / f'{name}.ts']], check=True,
                       stdout=subprocess.DEVNULL, timeout=20)


if __name__ == '__main__':
    generate()
