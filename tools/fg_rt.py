#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""OpenFgRuntime.dll (D3D12) against the numpy reference, the RTX and the Vulkan harness (docs/FASE8-RUNTIME.md).

    python tools/fg_rt.py init [WxH ...]          # build the DL1Net / DL2Net convf variants for these sizes (glslang)
    python tools/fg_rt.py stage <dir>             # <dir>/openfg for a package: the kernels and every net / net-gfx11 variant
    python tools/fg_rt.py check <dir>/openfg [--create]   # fails when a set misses a variant some supported size takes
    python tools/fg_rt.py seq [--preset A] [--mult 4] [--frames 10] [--save 1,10] [--dll path\\nvngx_dlssg.dll] [--loop N]

seq: f0..frames through the runtime as a host would (raw kit frames as RGBA8 / R32F / RG16F textures), saves the
generated frames of `--save` and compares them with <cases>/1080_<mult>x[_A]/f<f>/g<k>_out.npy (numpy, seq from f1
state there, so only a reference), the RTX frames, and the Vulkan harness' last sequence frame
(<harness>/out_g<k>_out.bin, default <case>/seq_fg = f10 of `fg_gpu.py --mode seq --from0 --dl1 fg [--dl2 fg]`).
Outputs in --out (default out/rt, preset A out/rt_A).
"""
import argparse, glob, os, re, shutil, subprocess, sys
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'ref'))
STAGE = os.environ.get('OFG_STAGE') or os.path.join(ROOT, 'runtime', 'build', 'stage')
EXE = os.path.join(STAGE, 'ofg_rt_validate.exe')
NAMES = os.path.join(STAGE, 'ofg_net_names.exe')
# the sets a package carries: folder -> extra convf defines (net.hpp builds net-gfx11 the same way)
SETS = {'net': [], 'net-gfx11': ['-DOFG_GFX11=1']}
SPV = os.path.join(STAGE, 'openfg')
CACHE = os.path.join(ROOT, 'out', 'rt', 'cache')
DLL = os.path.join(os.path.dirname(ROOT), 'opti', 'dist', 'nvngx', 'nvngx_dlssg.dll')
GLSLANG = os.path.join(os.environ.get('VULKAN_SDK', r'C:\VulkanSDK\1.4.357.0'), 'Bin', 'glslangValidator.exe')
SIZES = ['1920x1080', '1600x900', '1680x1050', '1920x1200', '1280x720', '1366x768', '1280x800', '1440x900', '1600x1200',
         '2048x1080', '2048x1152', '2560x1440', '3440x1440', '2560x1080', '3840x2160', '3840x1600', '2560x1600', '3200x1800',
         '2880x1620', '3840x1080', '1920x1440', '2304x1440']


def init(sizes, dll, cache):
    # preset A builds the DL1Net and the DL2Net variants
    env = dict(os.environ, OFG_GLSLANG=GLSLANG, OFG_SHADER_SRC=os.path.join(ROOT, 'gpu_fg', 'shaders', 'net'), OFG_DESTROY_NOW='1',
               OFG_VAL_PRESET='A')
    for s in sizes:
        w, h = s.split('x')
        r = subprocess.run([EXE, '--init', w, h, dll, SPV, cache], capture_output=True, text=True, env=env)
        if r.returncode:   # sizes preset A does not take: the DL1Net variants only
            r = subprocess.run([EXE, '--init', w, h, dll, SPV, cache], capture_output=True, text=True, env=dict(env, OFG_VAL_PRESET='C'))
        print(r.stdout.strip(), r.stderr.strip()[-400:] if r.returncode else '')
    print(len(os.listdir(os.path.join(SPV, 'net'))), 'convf variants in', os.path.join(SPV, 'net'))


def variants(dll, net):
    # every convf variant the runtime may ask of this set, over all the sizes it accepts (runtime/validate/net_names.cpp)
    r = subprocess.run([NAMES, dll, net], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'ofg_net_names {net}: {r.stderr.strip()}')
    return sorted(set(r.stdout.split()))


def convf(name, out, extra):
    v = re.match(r'cf_r(\d+)_n(\d+)_s(\d+)_v(\d+)_u(\d+)_p(\d+)_t(\d+)_c(\d+)_l(\d+)_e(\d+)_k(\d+)_o(\d+)_q(\d+)', name).groups()
    keys = ['R', 'NB', 'SG', 'VEC', 'UPIN', 'POOL', 'TR', 'CHAIN', 'LDS', 'SEP', 'KEEP32', 'OR', 'K1CB']
    ks = re.search(r'_x(\d+)', name)
    src = os.path.join(ROOT, 'gpu_fg', 'shaders', 'net')
    d = [f'-D{k}={x}' for k, x in zip(keys, v)] + [f'-DKS={ks.group(1) if ks else 1}', f'-DACC16={int(name.endswith("_a"))}']
    r = subprocess.run([GLSLANG, '-V', '--target-env', 'vulkan1.3'] + d + extra + [f'-I{src}/include', '-o', os.path.join(out, name + '.spv'),
                        os.path.join(src, 'convf.comp')], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'glslang {name}: {r.stdout[-800:]}')


def stage(a):
    # a fresh folder each time: the build's own openfg/net only gathers what earlier --init runs made (test 31 shipped
    # seven variants nothing used and lacked one 1280x720 takes)
    dst = os.path.join(a.dir, 'openfg')
    if os.path.exists(dst):
        shutil.rmtree(dst)
    os.makedirs(dst)
    for f in glob.glob(os.path.join(SPV, '*.spv')):
        shutil.copy2(f, dst)
    for net, extra in SETS.items():
        os.makedirs(os.path.join(dst, net))
        names = variants(a.dll, net)
        for n in names:
            convf(n, os.path.join(dst, net), extra)
        print(net, len(names), 'variants')
    check(argparse.Namespace(dir=dst, dll=a.dll, create=False))


def check(a):
    bad = []
    srcs = glob.glob(os.path.join(ROOT, 'gpu_fg', 'shaders', '*.comp')) + glob.glob(os.path.join(ROOT, 'runtime', 'shaders', '*.comp'))
    bad += [f'missing kernel {os.path.basename(s)[:-5]}.spv' for s in srcs
            if not os.path.exists(os.path.join(a.dir, os.path.basename(s)[:-5] + '.spv'))]
    for net in SETS:
        have = {f[:-4] for f in os.listdir(os.path.join(a.dir, net))} if os.path.isdir(os.path.join(a.dir, net)) else set()
        want = set(variants(a.dll, net))
        bad += [f'{net}: missing {n}' for n in sorted(want - have)]
        bad += [f'{net}: not used by any size {n}' for n in sorted(have - want)]
        print(f'{net}: {len(have & want)}/{len(want)} variants')
    if a.create:   # the runtime itself, no glslang, every listed size and preset on each set
        env = {k: v for k, v in os.environ.items() if k not in ('OFG_GLSLANG', 'OFG_SHADER_SRC')}
        cache = os.path.join(os.path.dirname(a.dir), 'cache')
        for net in SETS:
            for s in SIZES:
                for p in 'CA':
                    r = subprocess.run([EXE, '--init', *s.split('x'), a.dll, a.dir, cache], capture_output=True, text=True,
                                       env=dict(env, OFG_NET_SET=net, OFG_VAL_PRESET=p, OFG_DESTROY_NOW='1'))
                    line = (r.stdout.strip().splitlines() or [''])[-1]
                    if r.returncode and 'not supported' not in line:
                        bad.append(f'{net} {s} {p}: {line}')
            print(net, 'created at', len(SIZES), 'sizes')
    for b in bad:
        print('FAIL', b)
    if bad:
        sys.exit(1)
    print('OK', a.dir)


def seq(a):
    from bench import Scene, RTX, psnr
    sc, rtx = Scene(a.key), RTX()
    cams = {c['frame']: c['camera'] for c in rtx.manifest(rtx.run(a.key, a.mult, a.preset))['frames']}
    tag = '' if (a.key, a.preset, a.mult) == ('1080', 'C', 4) else f'_{a.key}_{a.preset}_{a.mult}x'
    out = os.path.join(a.out, 'seq' + tag)
    mdir = os.path.join(out, 'M')
    os.makedirs(mdir, exist_ok=True)
    for f in range(a.frames + 1):
        if os.environ.get('OFG_RT_ZERO_M'):   # a host without camera matrices (FG Input Upscaler / FSR FG)
            np.zeros(32, np.float32).tofile(os.path.join(mdir, f'M{f:04d}.bin'))
            continue
        m = np.array(cams[f]['clip_to_prev_clip'], np.float64).reshape(4, 4)   # and its inverse, as Streamline gives both
        np.concatenate([m.astype(np.float32).ravel(), np.linalg.inv(m).astype(np.float32).ravel()]).tofile(os.path.join(mdir, f'M{f:04d}.bin'))
    cmd = [EXE, sc.dir, mdir, out, a.dll, SPV, os.path.join(a.out, 'cache'), str(a.frames), str(a.mult), a.save] + (['--loop', str(a.loop)] if a.loop else [])
    env = dict(os.environ, OFG_DESTROY_NOW='1', OFG_VAL_PRESET=a.preset, OFG_VAL_SIZE=f'{sc.w}x{sc.h}', OFG_VAL_RSIZE=f'{sc.rw}x{sc.rh}')
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    print(r.stdout.strip())
    if r.returncode:
        sys.exit(r.stderr)
    print('\n'.join(l for l in r.stderr.splitlines() if l.startswith('[ofg 0] OpenFG ready') or 'DL1Net' in l))
    base = os.path.join(a.cases, f'{a.key}_{a.mult}x' + ('' if a.preset == 'C' else '_' + a.preset))
    hv = a.harness or os.path.join(base, 'seq_fg')
    kept = set(rtx.kept(a.key, a.mult, a.preset))
    for f in [int(x) for x in a.save.split(',')]:
        for k in range(1, a.mult):
            g8 = np.fromfile(os.path.join(out, f'f{f:04d}_g{k}.rgba8'), np.uint8).reshape(sc.h, sc.w, 4)
            g = g8.astype(np.float32) / np.float32(255)
            line = f'f{f} g{k}:'
            d = os.path.join(base, f'f{f}')
            if os.path.exists(os.path.join(d, f'g{k}_out.npy')):
                line += f' x numpy {psnr(g, np.load(os.path.join(d, f"g{k}_out.npy"))):.2f} dB'
            if os.path.exists(os.path.join(d, f'g{k}_rtx.npy')):
                line += f' | x RTX {psnr(g, np.load(os.path.join(d, f"g{k}_rtx.npy"))):.2f} dB'
            elif (f, k) in kept:
                line += f' | x RTX {psnr(g, rtx.frame(a.key, a.mult, a.preset, f, k)):.2f} dB'
            vk = os.path.join(hv, f'out_g{k}_out.bin')
            if f == a.frames and a.key == '1080' and os.path.exists(vk):
                v = np.fromfile(vk, np.uint8).reshape(1080, 1920, 4)
                n = int((v != g8).any(-1).sum())
                line += f' | x Vulkan harness seq f{f}: {"bit a bit" if n == 0 else f"{n} px differ, {psnr(g, v.astype(np.float32) / 255):.2f} dB"}'
            print(line)


def crop(a):
    """Center crop W x H of the 1080p kit (frames, depth, MVs; ClipToPrevClip moved to the crop's clip space:
    M' = S M S^-1, S = diag(W/1920, H/1080, 1, 1), row vectors) through the runtime, against the RTX frames cropped
    the same way. Not a bit-exact test (the RTX saw the whole frame): a check that other sizes run sanely."""
    from bench import Scene, RTX, psnr
    W, H = (int(x) for x in a.size.split('x'))
    sc, rtx = Scene('1080'), RTX()
    cams = {c['frame']: c['camera'] for c in rtx.manifest(rtx.run('1080', 4, a.preset))['frames']}
    x0, y0 = (1920 - W) // 2, (1080 - H) // 2
    out = os.path.join(a.out, f'crop_{W}x{H}')
    src = os.path.join(out, 'scene')
    for n, bpp in (('backbuffer', 4), ('hudless', 4), ('ui', 4), ('depth', 4), ('motion_vectors', 4)):
        os.makedirs(os.path.join(src, n), exist_ok=True)
        for f in range(a.frames + 1):
            r = np.frombuffer(sc.raw(n, f), np.uint8).reshape(1080, 1920 * bpp)
            r[y0:y0 + H, x0 * bpp:(x0 + W) * bpp].tofile(os.path.join(src, n, f'{f:04d}.raw'))
    mdir = os.path.join(out, 'M')
    os.makedirs(mdir, exist_ok=True)
    S = np.diag([W / 1920, H / 1080, 1.0, 1.0])
    for f in range(a.frames + 1):
        m = np.array(cams[f]['clip_to_prev_clip'], np.float64).reshape(4, 4)
        mc = S @ m @ np.linalg.inv(S)
        np.concatenate([mc.astype(np.float32).ravel(), np.linalg.inv(mc).astype(np.float32).ravel()]).tofile(os.path.join(mdir, f'M{f:04d}.bin'))
    env = dict(os.environ, OFG_DESTROY_NOW='1', OFG_VAL_SIZE=f'{W}x{H}', OFG_VAL_PRESET=a.preset)
    r = subprocess.run([EXE, src, mdir, out, a.dll, SPV, os.path.join(a.out, 'cache'), str(a.frames), '4', a.save], capture_output=True, text=True, env=env)
    print(r.stdout.strip().splitlines()[0] if r.stdout else '')
    if r.returncode:
        sys.exit(r.stderr)
    base = os.path.join(a.cases, '1080_4x' + ('' if a.preset == 'C' else '_' + a.preset))
    for f in [int(x) for x in a.save.split(',')]:
        for k in (1, 2, 3):
            g = np.fromfile(os.path.join(out, f'f{f:04d}_g{k}.rgba8'), np.uint8).reshape(H, W, 4).astype(np.float32) / np.float32(255)
            rt = os.path.join(base, f'f{f}', f'g{k}_rtx.npy')
            if os.path.exists(rt):
                ref = np.load(rt)[y0:y0 + H, x0:x0 + W]
                inner = (slice(32, H - 32), slice(32, W - 32))
                print(f'{W}x{H} f{f} g{k}: x RTX (crop) {psnr(g, ref):.2f} dB, without a 32 px border {psnr(g[inner], ref[inner]):.2f} dB')


PQ = dict(m1=0.1593017578125, m2=78.84375, c1=0.8359375, c2=18.8515625, c3=18.6875)
TO709 = np.array([[1.6604910, -0.5876411, -0.0728499], [-0.1245505, 1.1328999, -0.0083494], [-0.0181508, -0.1005789, 1.1187297]])
TO2020 = np.array([[0.6274040, 0.3292820, 0.0433136], [0.0690970, 0.9195400, 0.0113612], [0.0163916, 0.0880132, 0.8955950]])


def pq_inv(e):
    p = np.clip(e, 0, 1) ** (1 / PQ['m2'])
    return (np.maximum(p - PQ['c1'], 0) / (PQ['c2'] - PQ['c3'] * p)) ** (1 / PQ['m1'])


def pq(y):
    p = np.clip(y, 0, 1) ** PQ['m1']
    return ((PQ['c1'] + PQ['c2'] * p) / (1 + PQ['c3'] * p)) ** PQ['m2']


def hdr(a):
    """The kit through an HDR swapchain: rgba16f = the 8-bit values taken as PQ BT.2020 codes and turned into scRGB
    (f16), so the runtime's scRGB -> PQ ingest gives the SDR chain back up to f16 rounding; rgb10a2 = the values as
    10-bit codes. The output is turned back into code values and compared with the SDR runtime, numpy and the RTX."""
    from bench import Scene, RTX, psnr
    sc, rtx = Scene('1080'), RTX()
    out = os.path.join(ROOT, 'out', 'rt', f'hdr_{a.fmt}')
    src = os.path.join(out, 'scene')
    for n in ('backbuffer', 'hudless', 'ui', 'depth', 'motion_vectors'):
        os.makedirs(os.path.join(src, n), exist_ok=True)
        for f in range(a.frames + 1):
            raw = sc.raw(n, f)
            if n in ('backbuffer', 'hudless'):
                c = np.frombuffer(raw, np.uint8).reshape(-1, 4).astype(np.float64) / 255
                if a.fmt == 'rgba16f':
                    lin = pq_inv(c[:, :3]) @ TO709.T * 125.0
                    raw = np.concatenate([lin, np.ones((len(c), 1))], 1).astype(np.float16).tobytes()
                else:
                    k = np.round(c[:, :3] * 1023).astype(np.uint32)
                    raw = (k[:, 0] | (k[:, 1] << 10) | (k[:, 2] << 20) | (3 << 30)).astype(np.uint32).tobytes()
            open(os.path.join(src, n, f'{f:04d}.raw'), 'wb').write(raw)
    cams = {c['frame']: c['camera'] for c in rtx.manifest(rtx.run('1080', 4, 'C'))['frames']}
    mdir = os.path.join(out, 'M')
    os.makedirs(mdir, exist_ok=True)
    for f in range(a.frames + 1):
        m = np.array(cams[f]['clip_to_prev_clip'], np.float64).reshape(4, 4)
        np.concatenate([m.astype(np.float32).ravel(), np.linalg.inv(m).astype(np.float32).ravel()]).tofile(os.path.join(mdir, f'M{f:04d}.bin'))
    env = dict(os.environ, OFG_DESTROY_NOW='1', OFG_VAL_FMT=a.fmt)
    r = subprocess.run([EXE, src, mdir, out, a.dll, SPV, CACHE, str(a.frames), '4', a.save], capture_output=True, text=True, env=env)
    print(r.stdout.strip().splitlines()[0] if r.stdout else '')
    if r.returncode:
        sys.exit(r.stderr)
    base = os.path.join(ROOT, 'out', 'gpu_fg', '1080_4x')
    for f in [int(x) for x in a.save.split(',')]:
        for k in (1, 2, 3):
            b = open(os.path.join(out, f'f{f:04d}_g{k}.rgba8'), 'rb').read()
            if a.fmt == 'rgba16f':
                lin = np.frombuffer(b, np.float16).reshape(-1, 4)[:, :3].astype(np.float64)
                g = pq(lin / 125.0 @ TO2020.T)
            else:
                w = np.frombuffer(b, np.uint32)
                g = np.stack([w & 1023, (w >> 10) & 1023, (w >> 20) & 1023], -1) / 1023.0
            g = np.concatenate([g, np.ones((len(g), 1))], 1).reshape(1080, 1920, 4).astype(np.float32)
            # the reference frames are 8-bit (the DLL's FG Lite output); the HDR output is not: compare it in 8 bits too,
            # else the 8-bit step alone reads as ~59 dB
            if a.q8:
                g = (np.round(np.clip(g, 0, 1) * 255) / 255).astype(np.float32)
            line = f'{a.fmt} f{f} g{k}:'
            sdr = os.path.join(ROOT, 'out', 'rt', 'seq', f'f{f:04d}_g{k}.rgba8')
            if os.path.exists(sdr):
                line += f' x SDR runtime {psnr(g, np.fromfile(sdr, np.uint8).reshape(1080, 1920, 4).astype(np.float32) / 255):.2f} dB'
            d = os.path.join(base, f'f{f}')
            if os.path.exists(os.path.join(d, f'g{k}_out.npy')):
                line += f' | x numpy {psnr(g, np.load(os.path.join(d, f"g{k}_out.npy"))):.2f} dB'
            if os.path.exists(os.path.join(d, f'g{k}_rtx.npy')):
                line += f' | x RTX {psnr(g, np.load(os.path.join(d, f"g{k}_rtx.npy"))):.2f} dB'
            print(line)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cmd', choices=['init', 'seq', 'crop', 'hdr', 'stage', 'check'])
    ap.add_argument('dir', nargs='?', help='stage: package folder; check: its openfg folder')
    ap.add_argument('--create', action='store_true', help='check: also create the runtime at every listed size (slow)')
    ap.add_argument('--fmt', default='rgba16f')
    ap.add_argument('--q8', action='store_true')
    ap.add_argument('--size', default='1600x900')
    ap.add_argument('sizes', nargs='*')
    ap.add_argument('--frames', type=int, default=10)
    ap.add_argument('--save', default='1,10')
    ap.add_argument('--dll', default=DLL)
    ap.add_argument('--loop', type=int, default=0)
    ap.add_argument('--key', default='1080')
    ap.add_argument('--preset', default='C', choices=['C', 'A'])
    ap.add_argument('--mult', type=int, default=4)
    ap.add_argument('--out', help='outputs (default out/rt, preset A out/rt_A)')
    ap.add_argument('--cases', default=os.path.join(ROOT, 'out', 'gpu_fg'), help='numpy cases (tools/fg_case.py)')
    ap.add_argument('--harness', help='Vulkan harness seq folder (default <case>/seq_fg)')
    a = ap.parse_args()
    a.out = a.out or os.path.join(ROOT, 'out', 'rt' if a.preset == 'C' else 'rt_A')
    if a.cmd == 'stage':
        stage(a)
    elif a.cmd == 'check':
        check(a)
    elif a.cmd == 'init':
        init(([a.dir] if a.dir else []) + a.sizes or SIZES, a.dll, os.path.join(a.out, 'cache'))
    elif a.cmd == 'crop':
        crop(a)
    elif a.cmd == 'hdr':
        hdr(a)
    else:
        seq(a)


if __name__ == '__main__':
    main()
