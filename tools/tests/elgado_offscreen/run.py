"""Run the real game offscreen on Android. Use --help or a subcommand's --help."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile
import zlib


HERE = Path(__file__).resolve().parent
ORACLES = ('live.d24s8', 'reference.d24s8', 'candidate.d24s8')
MODES = ('survey', 'strict', 'raw', 'packed', 'packed-live')
q = shlex.quote


def require(condition, message):
    if not condition:
        raise ValueError(message)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + '\n', encoding='utf8')


def build_runner(ndk, output):
    bin_dir = ndk / 'toolchains/llvm/prebuilt'
    compiler = next((p for p in sorted(bin_dir.glob('*/bin/clang++*'))
                     if p.name in ('clang++', 'clang++.exe')), None)
    require(compiler, f'Android NDK clang++ missing under {bin_dir}')
    output.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([compiler, '--target=aarch64-linux-android30', '--driver-mode=g++', '-O2',
                    '-std=c++20', '-I' + str(HERE.parents[2] / 'runtime/src'), HERE / 'offscreen.cpp',
                    '-ldl', '-lmediandk', '-landroid', '-llog', '-static-libstdc++', '-o', output], check=True)


def device_path(path):
    require(path.startswith('/') and not any(c in path for c in '\n\r\0'), f'Expected absolute Android path: {path}')
    return path


class Device:
    def __init__(self, adb, serial):
        self.cmd = [adb] + (['-s', serial] if serial else [])

    def call(self, *args, timeout=120):
        result = subprocess.run([*self.cmd, *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
        if result.returncode:
            raise RuntimeError(f'adb {args[0]} failed: ' + (result.stderr + result.stdout).decode(errors='replace').strip())
        return result.stdout

    def shell(self, script):
        return self.call('shell', script).decode('utf8', errors='replace').strip()

    def push(self, src, dest):
        self.call('push', src, dest, timeout=3600)

    def mkdir(self, dest):
        self.shell('mkdir -p ' + q(dest))

    def source(self, src, dest, directory=False):
        """Copy the contents into a new, run-owned destination."""
        if directory:
            self.mkdir(dest)
        if src.startswith('device:'):
            remote = device_path(src[7:])
            kind = '-d' if directory else '-f'
            suffix = '/.' if directory else ''
            self.shell(f'test {kind} {q(remote)} && cp -RL {q(remote + suffix)} {q(dest)}')
        else:
            p = Path(src).resolve()
            require(p.is_dir() if directory else p.is_file(), f'Missing source: {p}')
            self.push(str(p) + ('/.' if directory else ''), dest)

    def text(self, src):
        if src.startswith('device:'):
            return self.call('exec-out', 'cat ' + q(device_path(src[7:]))).decode('utf8')
        return Path(src).read_text(encoding='utf-8-sig')

    def exists(self, src):
        if src.startswith('device:'):
            return self.shell('if test -e ' + q(device_path(src[7:])) + '; then echo yes; fi') == 'yes'
        return Path(src).exists()


def child(src, name):
    return src.rstrip('/\\') + '/' + name


def png_from_ppm(data):
    magic, dims, cap, pixels = data.split(b'\n', 3)
    w, h = map(int, dims.split())
    require(magic == b'P6' and cap == b'255' and (w, h) == (1280, 720) and len(pixels) == w*h*3,
            'Invalid or incomplete Android screenshot')
    def chunk(name, body):
        return struct.pack('>I', len(body)) + name + body + struct.pack('>I', zlib.crc32(name + body))
    image = b''.join(b'\0' + pixels[i:i+w*3] for i in range(0, len(pixels), w*3))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(image, 1)) + chunk(b'IEND', b''))


def image_signature(path):
    """64x36 RGB block means from a native-size RGB/RGBA PNG (PNG filters 0..4)."""
    src = path.read_bytes()
    require(src.startswith(b'\x89PNG\r\n\x1a\n'), f'Expected PNG scene reference: {path}')
    at, compressed = 8, bytearray()
    channels = 0
    while at < len(src):
        size = struct.unpack_from('>I', src, at)[0]
        kind = src[at+4:at+8]
        data = src[at+8:at+8+size]
        require(zlib.crc32(kind+data) == struct.unpack_from('>I', src, at+8+size)[0], 'PNG checksum mismatch')
        at += 12+size
        if kind == b'IHDR':
            w,h,depth,color,compression,filtering,interlace = struct.unpack('>IIBBBBB', data)
            require((w,h,depth,compression,filtering,interlace) == (1280,720,8,0,0,0) and color in (2,6),
                    'Reference must be a non-interlaced 1280x720 RGB/RGBA PNG')
            channels = 3 if color == 2 else 4
        elif kind == b'IDAT': compressed.extend(data)
        elif kind == b'IEND': break
    require(channels, 'Missing PNG image header')
    decoded = zlib.decompress(compressed)
    row_size = 1280*channels
    require(len(decoded) == 720*(row_size+1), 'Invalid PNG pixel data length')
    means = [0]*(64*36*3)
    previous = bytes(row_size)
    for y in range(720):
        pos = y*(row_size+1)
        scheme = decoded[pos]
        row = bytearray(decoded[pos+1:pos+1+row_size])
        require(scheme <= 4, 'Invalid PNG row filter')
        if scheme:
            for i in range(row_size):
                left = row[i-channels] if i >= channels else 0
                above = previous[i]
                if scheme == 1: pred = left
                elif scheme == 2: pred = above
                elif scheme == 3: pred = (left+above)//2
                else:
                    corner = previous[i-channels] if i >= channels else 0
                    p = left+above-corner
                    a,b,c = abs(p-left),abs(p-above),abs(p-corner)
                    pred = left if a <= b and a <= c else above if b <= c else corner
                row[i] = (row[i]+pred) & 255
        for x in range(64):
            start = x*20*channels
            for c in range(3):
                means[3*(y//20*64+x)+c] += sum(row[start+c:start+20*channels:channels])
        previous = row
    return means


def screen_error(actual, reference_signature):
    current = image_signature(actual)
    return sum(abs(a-b) for a,b in zip(current, reference_signature)) / (len(current)*400*255)


def rows(log, marker):
    return [dict(pair.split('=', 1) for pair in line.split()[1:] if '=' in pair)
            for line in log.splitlines() if line.startswith(marker + ' ')]


def validate(mode, output, samples, warmup, ordinal):
    log = (output / 'game.log').read_text(encoding='utf8', errors='replace')
    require(not re.search(r'^(?:LIVE_AB_FATAL|BATCH_FATAL|DEPTH_AB invalid )', log, re.MULTILINE),
            'Runtime reported a failed experiment; inspect game.log')
    if mode == 'survey':
        text = (output / 'survey.tsv').read_text()
        frame_ids = {int(line.split()[1]) for line in text.splitlines() if line.startswith('P ')}
        require(len(frame_ids) == 6 and '\nD ' in text, 'Incomplete six-frame survey')
        spv = (output / 'hot-source.spv').read_bytes()
        require(len(spv) >= 20 and len(spv) % 4 == 0 and spv[:4] == b'\x03\x02\x23\x07', 'Invalid captured SPIR-V')
        return {'survey_frames': sorted(frame_ids), 'shader_sha256': hashlib.sha256(spv).hexdigest()}
    if mode == 'packed-live':
        records = rows(log, 'LIVE_AB')
        require(len(records) == samples and samples > warmup and samples % 4 == warmup % 4 == 0,
                'Expected complete warmup and measured ABBA blocks')
        for i, row in enumerate(records):
            require((int(row['seq']), int(row['block']), int(row['step']), row['arm'], int(row['warmup'])) ==
                    (i+1, i//4, i%4, 'ABBA'[i%4], int(i < warmup)), f'Broken ABBA order at row {i+1}')
            require(row['valid'] == '1' and row['fallback'] == 'none', f'Invalid live sample {i+1}')
            require(all(math.isfinite(float(row[k])) and float(row[k])>0 for k in ('thread_us','gpu_us')),
                    f'Missing real pass timing at live sample {i+1}')
            if row['arm'] == 'B':
                require(int(row['applied']) > 0 and row['tape_draws'] == row['draws'], f'Candidate inactive at {i+1}')
        result = {'live_samples': samples, 'warmup': warmup, 'measured_abba_blocks': (samples-warmup)//4}
    else:
        records = rows(log, 'DEPTH_AB')
        tapes = rows(log, 'DEPTH_AB_TAPE')
        require(len(records) == len(tapes) == samples and samples >= 2, 'Incomplete paired capture')
        for i, (row, tape) in enumerate(zip(records, tapes)):
            require(row['frame'] == tape['frame'] and int(tape['ordinal']) == int(row['pass']) == ordinal and
                    int(tape['sample']) == i+1 and tape['recorded'] == '1' and row['order'] == ('AB','BA')[i%2],
                    f'Broken paired sample {i+1}')
            require(row['equal'] == '1' and row['first_bad'] == '-1' and
                    all(row[k] == '0/0' for k in ('original_A_ds', 'original_B_ds', 'A_B_ds')),
                    f'D24/S8 mismatch at frame {row["frame"]}')
            require(all(math.isfinite(float(row[k])) and float(row[k])>0 for k in ('A_gpu_us','B_gpu_us','A_cpu_us','B_cpu_us')),
                    f'Missing real pass timing at paired sample {i+1}')
            require(int(row['pixels']) == 1280*720 and any(int(v) > 0 for v in row['live_changed_ds'].split('/')),
                    f'Empty or unexpected depth pass at {i+1}')
            if mode in ('raw', 'packed'):
                require(int(tape['applied']) > 0, f'Candidate inactive at {i+1}')
        buffers = [(output / name).read_bytes() for name in ORACLES]
        require(len(buffers[0]) == 1280*720*4 and buffers[0] == buffers[1] == buffers[2],
                'Saved live/reference/candidate D24S8 bytes differ or are incomplete')
        result = {'paired_frames': samples, 'abba_blocks': samples//2, 'unpaired_tail_frames': samples%2,
                  'oracle_bytes': len(buffers[0]),
                  'oracle_sha256': hashlib.sha256(buffers[0]).hexdigest()}
    frames = [int(r['frame']) for r in records]
    require(all(a < b for a, b in zip(frames, frames[1:])), 'Repeated or unordered sampled frame')
    return result


def prepare_driver(dev, source, library, remote, temp):
    if source == 'system':
        return
    root = remote + '/drivers'
    dev.mkdir(root)
    if dev.exists(child(source, 'elegido')):
        lines = dev.text(child(source, 'elegido')).splitlines()
        require(len(lines) >= 2, 'Invalid drivers/elegido')
        folder, lib = lines[:2]
        for n in (folder, lib):
            require(n not in ('', '.', '..') and PurePosixPath(n).name == n and '\\' not in n, 'Invalid selected driver name')
        dev.source(child(source, folder), root + '/' + folder, True)
    else:
        folder = 'selected'
        path = Path(source)
        if not source.startswith('device:') and path.is_file():
            unpack = temp / 'driver'
            unpack.mkdir()
            with zipfile.ZipFile(path) as z:
                for entry in z.infolist():
                    parts = PurePosixPath(entry.filename)
                    require(not parts.is_absolute() and '..' not in parts.parts and '\\' not in entry.filename
                            and ':' not in entry.filename, 'Invalid driver archive path')
                    if entry.is_dir(): continue
                    out = unpack.joinpath(*parts.parts)
                    out.parent.mkdir(parents=True, exist_ok=True)
                    out.write_bytes(z.read(entry))
            manifests = list(unpack.rglob('meta.json'))
            require(len(manifests) == 1 or library, 'Driver zip needs a unique meta.json or --driver-library')
            source = str(manifests[0].parent if len(manifests) == 1 else unpack)
        lib = library or json.loads(dev.text(child(source, 'meta.json')))['libraryName']
        require(re.fullmatch(r'[\w.+-]+\.so', lib), f'Invalid driver library name: {lib}')
        dev.source(source, root + '/' + folder, True)
    dev.shell(f'test -f {q(root+"/"+folder+"/"+lib)} && printf "%s\\n" {q(folder)} {q(lib)} > {q(root+"/elegido")}')


class Run:
    def __init__(self, args):
        self.args = args
        self.dev = Device(args.adb, args.serial)
        token = time.strftime('%Y%m%dT%H%M%SZ', time.gmtime()) + '-' + uuid.uuid4().hex[:12]
        self.output = args.output / (args.mode + '-' + token)
        self.remote = device_path(args.device_root.rstrip('/') + '/' + token)
        self.output.mkdir(parents=True)

    def shell(self, cmd):
        return self.dev.shell(f'cd {q(self.remote)} && {cmd}')

    def prepare(self, temp):
        a, dev, root = self.args, self.dev, self.remote
        dev.mkdir(str(PurePosixPath(root).parent))
        dev.shell('mkdir ' + q(root))
        data = root + '/data'
        dev.mkdir(data)
        with zipfile.ZipFile(a.apk) as z:
            prefix = 'lib/arm64-v8a/'
            for name in ('libnier.so', 'libnnsdk.so'):
                override = a.loader if name == 'libnier.so' else a.nnsdk
                if override:
                    dev.push(override, root+'/'+name)
                else:
                    path = temp / name
                    path.write_bytes(z.read(prefix+name))
                    dev.push(path, root+'/'+name)
            for entry in z.namelist():
                name = PurePosixPath(entry).name
                if entry == prefix+name and name not in ('libnier.so','libnnsdk.so') and name.endswith('.so'):
                    path = temp / name
                    path.write_bytes(z.read(entry))
                    dev.push(path, root+'/'+name)
        prepare_driver(dev, a.driver, a.driver_library, root, temp)
        dev.push(a.runner, root+'/offscreen')
        self.shell('chmod 700 offscreen')
        dev.source(a.save, data+'/save', True)
        require(self.shell('find data/save -type f | head -n 1'), 'Test save directory has no files')
        for name, src in [('user_id.txt', a.user_id), ('mhr.ini', a.ini), ('game_settings.txt', a.settings)]:
            if not src and a.profile and dev.exists(child(a.profile, name)): src = child(a.profile, name)
            if src: dev.source(src, data+'/'+name)
        if a.mods: dev.source(a.mods, data+'/mods', True)
        if a.cache:
            if a.cache.startswith('device:'):
                cache = device_path(a.cache[7:])
                dev.shell(f'test -d {q(cache)} && for f in {q(cache)}/spirv.bin {q(cache)}/pipelines*.bin; do '
                          f'if test -f "$f"; then cp -L "$f" {q(data)}/ || exit 1; fi; done')
            else:
                cache = Path(a.cache)
                require(cache.is_dir(), f'Missing cache directory: {cache}')
                for f in [cache/'spirv.bin', *sorted(cache.glob('pipelines*.bin'))]:
                    if f.is_file(): dev.push(f, data+'/'+f.name)
        paths = a.rutas
        if not paths and a.profile and dev.exists(child(a.profile, 'rutas.txt')):
            paths = child(a.profile, 'rutas.txt')
        routes = {}
        if paths:
            for line in dev.text(paths).splitlines():
                if '=' in line and not line.startswith('#'):
                    key, value = line.split('=', 1)
                    if key in ('exefs', 'romfs') or re.fullmatch(r'aoc [0-9]+', key): routes[key] = device_path(value)
        for name in ('exefs', 'romfs'):
            src = getattr(a, name)
            if src:
                if src.startswith('device:'): routes[name] = device_path(src[7:])
                else:
                    routes[name] = root+'/game/'+name
                    dev.source(src, routes[name], True)
            require(name in routes, f'Supply --{name} or --rutas/--profile')
        dev.shell(f'test -f {q(routes["exefs"]+"/main")} && test -d {q(routes["romfs"])}')
        routefile = temp/'rutas.txt'
        routefile.write_text(''.join(k+'='+v+'\n' for k,v in routes.items()), encoding='utf8')
        dev.push(routefile, data+'/rutas.txt')
        return routes['exefs']

    def launch(self, exefs):
        a = self.args
        settings = {'NIER_DATA': self.remote+'/data', 'NIER_INTERNO': self.remote, 'LD_LIBRARY_PATH': self.remote,
                    'LD_PRELOAD': 'libandroid.so:libmediandk.so:libaaudio.so:libvulkan.so',
                    'ELGADO_MODE': a.mode, 'DEPTH_AB_PAIRS': a.samples, 'DEPTH_AB_EVERY': a.every,
                    'DEPTH_AB_PASS': a.pass_ordinal, 'DEPTH_LIVE_SAMPLES': a.samples,
                    'DEPTH_LIVE_EVERY': a.every, 'DEPTH_LIVE_WARM': a.warmup}
        env = ' '.join(k+'='+q(str(v)) for k,v in settings.items())
        self.shell(f'(env {env} ./offscreen {q(exefs)} >game.log 2>&1 </dev/null & echo $! > runner.pid)')

    def process(self, stop=False):
        match = 'p=$(cat runner.pid) && [ "$(readlink /proc/$p/cwd)" = "$PWD" ] && [ "$(readlink /proc/$p/exe)" = "$PWD/offscreen" ]'
        if stop:
            self.shell(f'if {match}; then kill "$p"; fi')
            deadline = time.monotonic()+5
            while self.shell(f'if {match}; then echo alive; fi') == 'alive':
                if time.monotonic()>=deadline:
                    self.shell(f'if {match}; then kill -KILL "$p"; fi')
                    break
                time.sleep(.2)
        else:
            require(self.shell(f'if {match}; then echo alive; fi') == 'alive', 'Offscreen game exited; inspect game.log')

    def snapshot(self, name):
        # Rename the old copy before requesting a frame so a failure cannot return stale pixels.
        self.shell('if test -f snapshot.ppm; then mv snapshot.ppm last-snapshot.ppm; fi; touch snapshot.request')
        deadline = time.monotonic()+15
        while time.monotonic()<deadline:
            if self.shell('if test ! -f snapshot.request && test -s snapshot.ppm; then echo ready; fi') == 'ready':
                raw = self.dev.call('exec-out', 'cat '+q(self.remote+'/snapshot.ppm'))
                path = self.output/(name+'.png')
                path.write_bytes(png_from_ppm(raw))
                return path
            self.process()
            time.sleep(.2)
        raise TimeoutError('No fresh rendered frame for screenshot')

    def enter_scene(self):
        a = self.args
        deadline = time.monotonic()+a.enter_timeout
        next_visual = time.monotonic()
        reference = image_signature(a.scene_reference) if a.scene_reference else None
        while time.monotonic()<deadline:
            self.process()
            last = self.shell('grep "draws/frame=" game.log | tail -n 1')
            rate = re.search(r'draws/frame=([.0-9]+)', last)
            frames = self.shell('if test -f presented; then echo ready; fi') == 'ready'
            high_draws = rate and float(rate[1]) >= a.snapshot_draws
            if frames and (a.no_auto_enter or high_draws or (not rate and time.monotonic()>=next_visual)):
                next_visual=time.monotonic()+6
                image = self.snapshot('scene')
                if a.scene_reference:
                    error = screen_error(image, reference)
                    write_json(self.output/'scene.json', {'image': image.name, 'reference': str(a.scene_reference),
                        'reference_sha256': hashlib.sha256(a.scene_reference.read_bytes()).hexdigest(),
                        'mean_rgb_error': error, 'maximum': a.scene_error, 'matched': error <= a.scene_error})
                    if error <= a.scene_error: return
                else:
                    require(sys.stdin.isatty(), 'Visual scene verification needs an interactive terminal or --scene-reference')
                    answer = input(f'Inspect {image}. Type ELGADO if the port is visible, or press Enter to inspect again: ')
                    if answer.strip() == 'ELGADO':
                        write_json(self.output/'scene.json', {'image': image.name, 'confirmed': 'ELGADO', 'method': 'visual review'})
                        return
            if frames and not a.no_auto_enter and not high_draws:
                self.shell('echo 2 > buttons; sleep .2; echo 0 > buttons')
            time.sleep(1.15)
        raise TimeoutError('Elgado scene was not verified before timeout')

    def measure(self):
        a = self.args
        if a.mode == 'survey': self.shell('touch survey.arm')
        elif a.mode == 'packed-live': self.shell('touch stage.arm')
        else: self.shell('touch save-oracle && touch stage.arm')
        deadline = time.monotonic()+a.timeout
        while time.monotonic()<deadline:
            self.process()
            if a.mode == 'survey':
                # Close of the producer's six-frame file is observed via its file descriptor.
                done = self.shell('if test -s survey.tsv && test -s hot-source.spv && '
                    'ls -l /proc/$(cat runner.pid)/fd >/dev/null && ! ls -l /proc/$(cat runner.pid)/fd | grep -q "/survey.tsv$"; then echo done; fi')
                if done == 'done': break
            else:
                marker = '^LIVE_AB seq=' if a.mode == 'packed-live' else '^DEPTH_AB frame='
                n = int(self.shell('grep -c '+q(marker)+' game.log || true'))
                if n >= a.samples: break
            time.sleep(.5)
        else: raise TimeoutError(f'{a.mode} samples incomplete')
        self.snapshot('finished')

    def collect(self):
        mode = self.args.mode
        files = ('survey.tsv','hot-source.spv') if mode=='survey' else () if mode=='packed-live' else ORACLES
        for name in ('game.log', *files):
            if self.dev.exists('device:'+self.remote+'/'+name):
                self.dev.call('pull', self.remote+'/'+name, self.output/name)

    def run(self):
        a=self.args
        manifest={'mode':a.mode, 'remote':self.remote, 'output':str(self.output), 'status':'running',
                  'options':{k:str(v) for k,v in vars(a).items() if v is not None}}
        write_json(self.output/'run.json', manifest)
        print('Run directory', self.output, flush=True)
        try:
            manifest['serial']=self.dev.call('get-serialno').decode().strip()
            with tempfile.TemporaryDirectory() as scratch:
                exefs=self.prepare(Path(scratch))
            manifest['device_binaries']=dict(reversed(line.split(None,1)) for line in
                self.shell('sha256sum offscreen libnier.so libnnsdk.so').splitlines())
            try:
                self.launch(exefs)
                self.enter_scene()
                self.measure()
            except BaseException:
                try:
                    if self.shell('if test -f presented; then echo yes; fi') == 'yes':
                        self.snapshot('failure')
                except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
                    manifest['failure_snapshot_error']=str(exc)
                raise
            finally:
                try: self.collect()
                finally:
                    if self.dev.exists('device:'+self.remote+'/runner.pid'): self.process(stop=True)
            if a.driver!='system':
                require('custom driver:' in (self.output/'game.log').read_text(errors='replace') and
                        not self.dev.exists('device:'+self.remote+'/drivers/fallo'), 'Requested custom driver did not remain active')
            manifest['verification']=validate(a.mode,self.output,a.samples,a.warmup,a.pass_ordinal)
            manifest['status']='passed'
        except BaseException as exc:
            manifest.update(status='failed',error=str(exc))
            raise
        finally:
            write_json(self.output/'run.json',manifest)
        print(json.dumps(manifest['verification'],indent=2))


def parser():
    p=argparse.ArgumentParser(description=__doc__)
    sub=p.add_subparsers(dest='action',required=True)
    b=sub.add_parser('build-runner',help='Build the Android arm64 offscreen executable')
    b.add_argument('--ndk',type=Path,required=True)
    b.add_argument('--output',type=Path,required=True)
    r=sub.add_parser('run',help='Start one isolated game process and preserve its evidence')
    r.add_argument('--adb',default='adb')
    r.add_argument('--serial',help='ADB serial; omit when exactly one device is connected')
    r.add_argument('--mode',choices=MODES,required=True)
    r.add_argument('--apk',type=Path,required=True,help='APK with arm64 libnier.so/libnnsdk.so and custom-driver hooks')
    r.add_argument('--loader',type=Path,help='Override the APK loader')
    r.add_argument('--nnsdk',type=Path,help='Override APK runtime with the instrumented test build')
    r.add_argument('--runner',type=Path,required=True)
    r.add_argument('--output',type=Path,required=True,help='Parent of a new run directory')
    r.add_argument('--device-root',default='/data/local/tmp/elgado-offscreen',help='Parent of run-owned Android directories')
    r.add_argument('--driver',required=True,help='system, driver zip, extracted driver directory, or a drivers directory with elegido')
    r.add_argument('--driver-library',help='Library filename in an extracted driver without meta.json')
    r.add_argument('--save',required=True,help='Test save directory; host path or device:/absolute/path, cloned for each run')
    r.add_argument('--profile',help='Source directory for rutas.txt, user ID, mhr.ini and game settings')
    for option, description in [('exefs','ExeFS directory'),('romfs','RomFS directory'),('rutas','Dump path list, including DLC'),
        ('user-id','Account ID file paired with the save'),('settings','game_settings.txt file'),('ini','mhr.ini configuration'),
        ('mods','Mods directory'),('cache','Directory containing spirv.bin and pipelines*.bin')]:
        r.add_argument('--'+option,help=description+' (host path or device:/absolute/path)')
    r.add_argument('--scene-reference',type=Path,help='Verified 1280x720 RGB/RGBA PNG of the same Elgado view. Otherwise confirm the saved image interactively')
    r.add_argument('--scene-error',type=float,default=.055,help='Maximum mean RGB difference / 255 against the reference at 64x36')
    r.add_argument('--snapshot-draws',type=float,default=2300,help='Draw rate at which to request visual verification during automatic menu input')
    r.add_argument('--no-auto-enter',action='store_true',help='Use externally controlled input and request visual verification directly')
    r.add_argument('--samples',type=int,default=16,help='Total paired frames or total live samples including warm-up')
    r.add_argument('--warmup',type=int,default=4,help='Live warm-up samples, in complete ABBA blocks')
    r.add_argument('--every',type=int,default=5)
    r.add_argument('--pass-ordinal',type=int,default=0)
    r.add_argument('--enter-timeout',type=float,default=180)
    r.add_argument('--timeout',type=float,default=180)
    return p


def main(argv=None):
    args=parser().parse_args(argv)
    if args.action=='build-runner':
        build_runner(args.ndk,args.output)
        return
    require(args.samples>0 and args.every>0 and args.pass_ordinal>=0 and args.timeout>0 and args.enter_timeout>0,
            'Invalid sampling interval, sample count, pass ordinal or timeout')
    require(0 <= args.scene_error < 1, 'Invalid image difference threshold')
    if args.mode=='packed-live':
        require(0<=args.warmup<args.samples and args.warmup%4==args.samples%4==0,'Live mode requires complete ABBA blocks')
        require(args.pass_ordinal==0,'The live controller samples the first matching depth pass')
    elif args.mode!='survey': require(args.samples>=2,'Paired mode needs at least one AB/BA block')
    Run(args).run()


if __name__=='__main__':
    try: main()
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, ImportError, KeyError, zipfile.BadZipFile) as exc:
        sys.exit(str(exc))
