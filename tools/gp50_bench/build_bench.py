#!/usr/bin/env python3
"""Build the GP-50 cycle-bench packages (E23): one LiveWDF Lite played every block, DWT cycles read with 7E 14 (status).
  A: the player's hot code (process path, expf/tanhf, memcpy) and its state in the 32 KB bank (0x20000E00, as GP5_FAST)
  B: the same code and state in the 128 KB bank (0x10000000), copied there by fw_init
  C: A with the stock DSP flash-controller set-up (GP50_SFI_STOCK)
DSP: OpenGP5 platform at OPENGP5 + firmware/ here. Control app: taken unchanged from APP_IMAGE's 0x62 (a
platform/build_firmware.sh --gp50-package build, so every bench image keeps the boot guard and the loader entry).
Writes OUT/lite-bench-{A,B,C}.bin + OUT/sha256.txt.

usage: build_bench.py LIVEWDF_TREE OPENGP5_TREE APP_IMAGE PROFILE.json OUT"""
import hashlib, os, re, runpy, shutil, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ARM = ['-mcpu=cortex-m4', '-mthumb', '-mfpu=fpv4-sp-d16', '-mfloat-abi=hard']
HOT = re.compile(r'process|follow|\.(expf|tanhf|tanf|floorf|exp2f|logf|powf|sinf|cosf)$|^\.text$')


def run(*cmd, **kw):
    return subprocess.run(list(map(str, cmd)), check=True, text=True, capture_output=True, **kw).stdout


def main():
    tree, gp5, app_image, profile, out = map(Path, sys.argv[1:6])
    out.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix='gp50budget-bench-'))
    try:
        # blob, exported on the host at 44.1 kHz
        run('g++', '-std=c++20', '-O1', f'-I{tree}/plugin/source', f'-I{tree}/src', f'-I{tree}/embedded',
            HERE / 'export_main.cpp', '-o', tmp / 'export')
        (tmp / 'blob').mkdir()
        run(tmp / 'export', '44100', tmp / 'blob', profile)
        blob = (tmp / 'blob' / (profile.stem + '.lite')).read_bytes()
        state = int.from_bytes(blob[12:16], 'little')

        # the player plus the libm/libc members its block path calls, as one relocatable object
        lib = Path(run('arm-none-eabi-gcc', *ARM, '-print-file-name=libm.a').strip()).parent
        run('arm-none-eabi-g++', '-std=c++20', '-O2', *ARM, '-fno-exceptions', '-fno-rtti', '-ffunction-sections',
            '-fdata-sections', '-fno-math-errno', f'-I{tree}/plugin/source', '-c', tree / 'embedded/lite_player.cpp',
            '-o', tmp / 'lp.o')
        # the platform's own maths (gp5_math.c) replaces libm, built as build.py builds it; memcpy from newlib
        cflags = runpy.run_path(str(gp5 / 'platform/dsp/build.py'), run_name='bench')['CFLAGS']
        run('arm-none-eabi-gcc', *cflags, '-c', gp5 / 'platform/dsp/gp5_math.c', '-o', tmp / 'gp5_math.o')
        run('arm-none-eabi-ar', 'x', lib / 'libc.a', 'libc_a-memcpy.o', cwd=tmp)
        objs = [tmp / 'gp5_math.o', tmp / 'libc_a-memcpy.o']
        for o in (tmp / 'lp.o', tmp / 'libc_a-memcpy.o'):   # the platform has a memcpy of its own, in flash
            run('arm-none-eabi-objcopy', '--redefine-sym', 'memcpy=bench_memcpy', o)
        run('arm-none-eabi-ld', '-r', '-o', tmp / 'lite_all.o', tmp / 'lp.o', *objs)
        sections = re.findall(r'^\s*\d+\s+(\S+)', run('arm-none-eabi-objdump', '-h', tmp / 'lite_all.o'), re.M)
        hot = [s for s in sections if s.startswith(('.text', '.rodata')) and (HOT.search(s) or s in ('.text', '.rodata'))]

        app = None
        sys.path.insert(0, str(gp5 / 'tools'))
        import htfw
        header = htfw.parse(app_image.read_bytes())
        for entry in header['entries']:
            if entry['type'] == 0x62:
                start = header['payload_base'] + entry['doff']
                app = app_image.read_bytes()[start:start + entry['dlen']]
        pack = runpy.run_path(str(gp5 / 'platform/nds32/pack.py'))['gp50_image']

        sums = []
        for image, target in (('A', '.data_fast'), ('B', '.large_code'), ('C', '.data_fast')):
            work = tmp / image
            shutil.copytree(gp5 / 'platform', work / 'platform', symlinks=True)
            os.symlink(gp5 / 'tools', work / 'tools')
            fw = work / 'firmware'
            shutil.copytree(HERE / 'firmware', fw)
            shutil.copy(tree / 'embedded/lite_player.h', fw / 'dsp')
            (work / 'platform/dsp/gp5_math.c').write_text('/* built into lite_hot.o */\n')
            (fw / 'dsp/bench_blob.h').write_text(
                f'#define BENCH_STATE_BYTES {state}u\nstatic const unsigned char bench_blob[{len(blob)}] '
                '__attribute__((aligned(8))) = {' + ','.join(map(str, blob)) + '};\n')
            renamed = work / 'lite_hot.o'
            run('arm-none-eabi-objcopy', *[f'--rename-section={s}={target}{s}' for s in hot], tmp / 'lite_all.o', renamed)
            link = work / 'platform/dsp/link.ld'
            if image == 'B':
                text = link.read_text().replace(
                    '  .large (NOLOAD)',
                    '  .large_code : { __large_code_start = .; *(.large_code*) . = ALIGN(4); __large_code_end = .; } > LARGE AT > FLASH\n'
                    '  __large_code_load = LOADADDR(.large_code);\n  .large (NOLOAD)')
                link.write_text(text)
                script = work / 'platform/dsp/build.py'   # its objcopy keeps only .text and .data: add the copied code
                script.write_text(script.read_text().replace('"--only-section=.data",', '"--only-section=.data", "--only-section=.large_code",'))
            build = runpy.run_path(str(work / 'platform/dsp/build.py'), run_name='bench')
            build['LIBS'][:0] = [str(renamed), str(lib / 'libc.a'), str(lib / 'libm.a')]
            raw = work / 'dsp.bin'
            sys.argv = ['build.py', str(raw), '--gp50-raw', '--src', 'responder.c', '--firmware', str(fw)]
            sys.argv += {'B': ['-D', 'BENCH_LARGE'], 'C': ['-D', 'GP50_SFI_STOCK']}.get(image, [])
            print(f'image {image}:', flush=True)
            keep = work / 'elf'
            keep.mkdir()

            class Keep:                                   # build.py links in a TemporaryDirectory: keep its ELF
                def __enter__(self): return str(keep)
                def __exit__(self, *a): return False
            build['tempfile'].TemporaryDirectory = Keep
            build['main']()
            shutil.copy(keep / 'hello.elf', out / f'lite-bench-{image}.elf')
            package = out / f'lite-bench-{image}.bin'
            package.write_bytes(pack(app, raw.read_bytes()))
            sums.append(f'{hashlib.sha256(package.read_bytes()).hexdigest()}  {package.name}')
        (out / 'sha256.txt').write_text('\n'.join(sums) + '\n')
        print('\n'.join(sums))
    finally:
        shutil.rmtree(tmp)


if __name__ == '__main__':
    main()
