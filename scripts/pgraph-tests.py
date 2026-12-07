#!/usr/bin/env python3
"""nxdk_pgraph_tests (abaire's hardware-verified NV2A test ISO) on a fork build, against the HW goldens.

    pgraph-tests.py setup [--iso-release TAG] [--upstream COMMIT] [--refresh]
    pgraph-tests.py run APP --out DIR [--suites relevant|rest|all|FILE] [--suite NAME]...
                        [--test 'Suite::Name']... [--kk] [--env K=V]... [--set TABLE.KEY=V]...
                        [--bundle APP] [--stall S] [--timeout S] [--retries N] [--keep] [--no-compare]
    pgraph-tests.py compare RUN [--vs RUN|upstream[:COMMIT]] [--csv FILE] [--top N]

Each takes --cache DIR (default $XEMU_PGRAPH_CACHE, else
~/Library/Caches/xemu-pgraph-tests); nothing it downloads is committed.

setup fills the cache, each download in a new directory of its own, a
release asset checked against GitHub's sha256 digest. The sha256 of the
ISO and extract-xiso go into <cache>/manifest.json at the first download;
setup and run check them, setup prints them.
  venv/               nxdk-pgraph-test-runner 0.1.30, Pillow, numpy
  iso/<tag>/          the latest abaire/nxdk_pgraph_tests release (or --iso-release TAG):
                      the ISO and sample-config.json (suite and test names)
  extract-xiso/<tag>/ XboxDev/extract-xiso's macOS build (the runner repacks the ISO with it)
  golden/             abaire/nxdk_pgraph_tests_golden_results, shallow
  upstream/<sha12>/   --upstream COMMIT: upstream xemu's own results at that commit, the vk_
                      ones of its xemu-project/xemu-nxdk_pgraph_tests_results archive branch
                      (a partial, sparse clone, ~150 MB)
A later setup reuses them; --refresh takes the latest ISO and extract-xiso
again and pulls the goldens.

run boots APP (a bundle clone, or a bare binary run in a refresh-clone.sh
clone of --bundle made in DIR; dist/ is refused) headless (MoltenVK
offscreen; --kk: XEMU_VK_DRIVER=kosmickrisp) through xemu_lease.py, on
clones of the fixture config's HDD and EEPROM with a harness-config.py
scratch config (muted, pad stubs), net.enable=true (the guest reaches the
runner's FTP server on 127.0.0.1 as 10.0.2.2 through xemu's NAT) and
surface_scale 1. It always avoids two traps:
  - perf.async_pipeline_compile=false: by default a draw whose pipeline is
    still compiling is skipped while the guest flips, and each test draws
    its geometry once (353 of 2061 images changed);
  - XEMU_BASE_PATH=DIR/xcache/: in the shared bench cache, thousands of
    surface_scale 1 pipelines would push the Azurik keys out of the
    vk_prewarm-*.bin manifests (2048 records).
--set comes after these, so it wins (an A/B of async compile itself); --env
cannot move XEMU_BASE_PATH. The runner repacks the ISO with only the chosen
suites (--suites: relevant, the 37 suites renderer work touches and the
default without --suite; rest; all; or a file, a name a line; --suite NAME
adds one) or tests (--test 'Suite::Name', repeatable, instead of any
suite), and restarts xemu after a crash, after --stall s without FTP
traffic (a launch still waiting for a lease slot does not count) or after
--timeout s, the finished tests skipped; a failed test gets --retries runs
of its own.
Output: DIR/results/<xemu version>/Darwin_arm64/vk_Apple_<driver>-offscreen/
gslv_n-a/ (gl_Apple_OpenGL-offscreen with --set display.renderer=OPENGL)
<Suite_Name>/<test>.png beside results.json (passed, failed, flaky) and
machine_info.txt; DIR/run.log (the runner's), DIR/xemu.log and
DIR/run_info.json (identity, load, settings). The HDD clone, caches and
work files go when the run ends, interrupted too (--keep keeps them; work/
stays after a harness failure). Then the run is compared with the goldens
(--no-compare skips it). Exit 1 on a harness failure: the runner's, a
driver other than the one asked for, no results.

compare grades RUN (a run dir or a suite root) against the goldens per
image on RGB (the tests' alpha is not displayed): px_any, px_gt2/16/64
(pixels whose largest channel delta exceeds 0/2/16/64), mad, max, psnr.
SAME: px_any 0; CLOSE: px_gt16 at most 0.1% of the image (307 px at
640x480); else DIFF (SIZE, NOGOLD; BAD: a PNG the upload cut short).
It prints SAME+CLOSE/n per suite and arm (--vs: another run, or
upstream's results from setup --upstream), the
tallies, per suite the images DIFF in RUN but SAME or CLOSE in the other
arm (worse) and the reverse (better), and the --top largest DIFFs.
Upstream's own perceptualdiff marks over half its images as differing
from HW: read the numbers relatively. Exit 0 whatever the DIFFs.
"""
import argparse, collections, contextlib, csv, glob, hashlib, importlib.util, json, os, re, shlex
import shutil, signal, subprocess, sys, tempfile, threading, time, urllib.request, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNNER = 'nxdk-pgraph-test-runner==0.1.30'
ISO_REPO, XISO_REPO = 'abaire/nxdk_pgraph_tests', 'XboxDev/extract-xiso'
ISO, SAMPLE, XISO_ZIP = 'nxdk_pgraph_tests_xiso.iso', 'sample-config.json', 'extract-xiso_macOS.zip'
GOLDEN_URL = 'https://github.com/abaire/nxdk_pgraph_tests_golden_results'
UPSTREAM_URL = 'https://github.com/xemu-project/xemu-nxdk_pgraph_tests_results'
# The suites renderer accuracy work touches (~1700 images); `rest` is the others (~3500).
RELEVANT = ('W param|Vertex shader rounding tests|Vertex shader exceptional ILU|'
            'Vertex shader ILU precision|Vertex shader exceptional MAC|Vertex shader exceptional MOV|'
            'Vertex shader exceptional paths|Clipping precision|Fog inf coord|Fog exceptional value|'
            'Fog eye space W|Fog planar vsh|Fog vsh|Fog param|Fog gen|Lighting Two Sided|Specular back|'
            'Specular|Material alpha|Material color source|Material color|Lighting control|Point size|'
            'Point params|Point sprite|Texture shadow comparator|Depth buffer|'
            'Depth buffer fixed function|Depth function|Depth Clamp|ZMinMaxControl|W buffering|Stencil|'
            'Stencil func|Alpha test stencil|Window clip|Viewport').split('|')
TAG = r'\w[\w.-]*'


def die(msg):
    sys.exit('pgraph-tests: ' + msg)


def say(msg):   # (sys.stdout is xemu.log while the runner runs)
    print('pgraph-tests: ' + msg, file=sys.__stdout__, flush=True)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def checked(cache, m, rel):
    """cache/rel, after its sha256 matched the one recorded at download."""
    p, want = os.path.join(cache, rel), m.get('sha256', {}).get(rel)
    if not want or not os.path.isfile(p):
        die(f'{rel} is missing from the cache: run `pgraph-tests.py setup`')
    if sha256(p) != want:
        die(f'{p}: sha256 differs from the {want[:12]} recorded at download; delete its directory '
            'and run setup again')
    return p


def git(*args, out=False):
    r = subprocess.run(['git', *args], text=True, stdout=subprocess.PIPE if out else None)
    if r.returncode:
        die(f'git {" ".join(args[:3])} failed ({r.returncode})')
    return (r.stdout or '').strip()


def fetch_release(cache, m, key, repo, tag, names):
    """Release assets `names` of repo (tag, or the latest) in cache/key/<tag>/, a new directory,
    each checked against GitHub's sha256 digest. Returns the tag."""
    url = f'https://api.github.com/repos/{repo}/releases/' + (f'tags/{tag}' if tag else 'latest')
    req = urllib.request.Request(url, headers={'User-Agent': 'xemu-pgraph-tests',
                                               'Accept': 'application/vnd.github+json'})
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            rel = json.load(r)
    except OSError as e:
        die(f'{url}: {e}')
    tag, assets = rel['tag_name'], {a['name']: a for a in rel.get('assets', [])}
    if not re.fullmatch(TAG, tag):   # a directory name: no '..'
        die(f'{repo}: odd release tag {tag!r}')
    dst = os.path.join(cache, key, tag)
    if os.path.isdir(dst):
        return tag
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix='.dl-', dir=os.path.dirname(dst))
    try:
        for n in names:
            asset = assets.get(n) or die(f'{repo} {tag} has no asset {n}')
            say(f'downloading {repo} {tag} {n} ({asset["size"] / 1e6:.1f} MB)')
            h, p = hashlib.sha256(), os.path.join(tmp, n)
            with urllib.request.urlopen(asset['browser_download_url'], timeout=120) as r, open(p, 'wb') as f:
                for b in iter(lambda: r.read(1 << 20), b''):
                    h.update(b)
                    f.write(b)
            want = (asset.get('digest') or '').removeprefix('sha256:')
            if os.path.getsize(p) != asset['size'] or (want and h.hexdigest() != want):
                die(f'{n}: size or sha256 differs from the release asset (GitHub digest {want[:12]})')
            if not want:
                say(f'{n}: GitHub lists no digest for it; sha256 {h.hexdigest()} recorded as is')
        os.rename(tmp, dst)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return tag


def setup(a, m):
    cache, sums = a.cache, m.setdefault('sha256', {})
    if a.iso_release and not re.fullmatch(TAG, a.iso_release):
        die(f'--iso-release {a.iso_release!r} is not a release tag')
    py = os.path.join(cache, 'venv', 'bin', 'python')
    if not os.path.isfile(py):
        say('creating the venv')
        subprocess.run([sys.executable, '-m', 'venv', os.path.join(cache, 'venv')], check=True)
    want = RUNNER.split('==')
    have = subprocess.run([py, '-I', '-c', 'import importlib.metadata as m, PIL, numpy; '
                           f'print(m.version({want[0]!r}))'], capture_output=True, text=True).stdout.strip()
    if have != want[1]:
        subprocess.run([py, '-I', '-m', 'pip', 'install', '-q', '--disable-pip-version-check',
                        RUNNER, 'pillow', 'numpy'], check=True)
    for key, repo, pin, names in (('iso', ISO_REPO, a.iso_release, (ISO, SAMPLE)),
                                  ('extract-xiso', XISO_REPO, None, (XISO_ZIP,))):
        tag = m.get(key) if not (a.refresh or pin) else None
        if not tag or not os.path.isdir(os.path.join(cache, key, tag)):
            tag = fetch_release(cache, m, key, repo, pin, names)
        d = os.path.join(key, tag)
        if key == 'extract-xiso':
            exe = os.path.join(cache, d, 'extract-xiso')
            if not os.path.isfile(exe):
                with zipfile.ZipFile(os.path.join(cache, d, XISO_ZIP)) as z:
                    member = [n for n in z.namelist() if os.path.basename(n) == 'extract-xiso']
                    if len(member) != 1:
                        die(f'{XISO_ZIP} holds no single extract-xiso: {z.namelist()}')
                    with z.open(member[0]) as src, open(exe, 'wb') as f:
                        shutil.copyfileobj(src, f)
                os.chmod(exe, 0o755)
            archs = subprocess.run(['lipo', '-archs', exe], capture_output=True, text=True).stdout.split()
            if 'arm64' not in archs:
                die(f'{exe} is {archs or "not a Mach-O"}, not arm64')
            names = (XISO_ZIP, 'extract-xiso')
        for n in names:
            rel = os.path.join(d, n)
            if rel not in sums:   # the first download's
                sums[rel] = sha256(os.path.join(cache, rel))
            checked(cache, m, rel)
            say(f'{key} {tag}: {n} sha256 {sums[rel]}')
        m[key] = tag
    g = os.path.join(cache, 'golden')
    if not os.path.isdir(g):
        git('clone', '-q', '--depth', '1', '--single-branch', GOLDEN_URL, g)
    elif a.refresh:
        git('-C', g, 'fetch', '-q', '--depth', '1', 'origin', 'HEAD')
        git('-C', g, 'reset', '-q', '--hard', 'FETCH_HEAD')
    m['golden'] = git('-C', g, 'log', '-1', '--format=%H %cs', out=True)
    say(f'goldens: {GOLDEN_URL} {m["golden"]}')
    if a.upstream:
        heads = git('ls-remote', '--heads', UPSTREAM_URL, 'archive/*', out=True).split('\n')
        hits = [h.split('refs/heads/')[1] for h in heads if re.search(
            r'-%s[0-9a-f]*$' % re.escape(a.upstream.lower()), h)]
        if len(hits) != 1:
            die(f'{len(hits)} archive branches match {a.upstream}; there are: ' +
                ', '.join(h.split('refs/heads/archive/')[-1] for h in heads if h))
        sha = hits[0].rsplit('-', 1)[1]
        u = os.path.join(cache, 'upstream', sha[:12])
        if not os.path.isdir(u):   # in a new dir, renamed once whole
            say(f'fetching upstream results {hits[0]} (vk_ only)')
            os.makedirs(os.path.dirname(u), exist_ok=True)
            tmp = tempfile.mkdtemp(prefix='.dl-', dir=os.path.dirname(u))
            try:
                git('clone', '-q', '--depth', '1', '--filter=blob:none', '--no-checkout', '--single-branch',
                    '-b', hits[0], UPSTREAM_URL, tmp)
                git('-C', tmp, 'sparse-checkout', 'set', '--no-cone', '/results/*/*/vk_*/')
                git('-C', tmp, 'checkout', '-q', hits[0])
                os.rename(tmp, u)
            finally:
                shutil.rmtree(tmp, ignore_errors=True)
        m.setdefault('upstream', {})[sha[:12]] = hits[0]
        say(f'upstream: {u} ({hits[0]})')
    with open(os.path.join(cache, 'manifest.json.tmp'), 'w') as f:
        json.dump(m, f, indent=1, sort_keys=True)
    os.replace(f.name, os.path.join(cache, 'manifest.json'))
    say('cache %s: %s' % (cache, subprocess.run(['du', '-sh', cache], capture_output=True,
                                                 text=True).stdout.split('\t')[0]))


def pick_suites(a, cfg):
    """The suite list to run (None: all, the ISO's own config), names as the ISO spells them;
    a.test too ('Suite::Name' as the ISO spells it: the runner matches them verbatim)."""
    known = cfg['test_suites']
    by = {n.replace(' ', '_').lower(): n for n in known}

    def suite(n):
        return by.get(n.strip().replace(' ', '_').lower()) or die(f'no suite {n!r} in this ISO')
    if a.test:   # those tests alone
        if a.suite or a.suites:
            die('--test runs only the tests named: drop --suite and --suites')
        tests = []
        for t in a.test:
            s, sep, n = t.partition('::')
            s = suite(s)
            if not sep or n not in known[s]:
                die(f'no test {t!r} in this ISO; {s} has {len(known[s])}: {", ".join(list(known[s])[:12])}')
            tests.append(f'{s}::{n}')
        a.test = sorted(set(tests))
        return sorted({t.split('::')[0] for t in a.test})
    if a.suites == 'all' and not a.suite:
        return None
    sel = a.suites or ('' if a.suite else 'relevant')
    base = {'relevant': RELEVANT, 'rest': [n for n in known if n not in RELEVANT], 'all': list(known),
            '': []}.get(sel)
    if base is None:
        try:
            base = [l.strip() for l in open(sel) if l.strip() and not l.startswith('#')]
        except OSError as e:
            die(f'--suites {sel}: not relevant, rest or all, and not a readable file ({e.strerror})')
    out = []
    for n in base + a.suite:
        s = suite(n)
        if s not in out:
            out.append(s)
    return out


def run(a, m):
    if not all(k in m for k in ('iso', 'extract-xiso', 'golden')):
        die(f'{a.cache} is not set up: run `pgraph-tests.py setup`')
    iso = checked(a.cache, m, os.path.join('iso', m['iso'], ISO))
    exiso = checked(a.cache, m, os.path.join('extract-xiso', m['extract-xiso'], 'extract-xiso'))
    cfg = json.load(open(checked(a.cache, m, os.path.join('iso', m['iso'], SAMPLE))))
    suites = pick_suites(a, cfg)
    for e in a.env:
        if not re.fullmatch(r'\w+=.*', e, re.S):
            die(f'--env {e!r}: want K=V')
        if e.startswith('XEMU_BASE_PATH='):
            die('--env XEMU_BASE_PATH: a run keeps its caches in DIR/xcache/, never in a shared one')
    out = os.path.abspath(a.out)
    if os.path.exists(out) and os.listdir(out):
        die(f'{out} is not empty: pick a new --out')
    spec = importlib.util.spec_from_file_location('bench_det', os.path.join(REPO, 'scripts/bench-det.py'))
    bd = importlib.util.module_from_spec(spec)   # its arms' helpers: identity, scratch, lease
    spec.loader.exec_module(bd)
    if bd.lease.in_dist(a.app):
        die(f"{a.app} is in dist/, the owner's bundle: pass a clone or a bare binary")
    sets = ['net.enable=true', 'display.quality.surface_scale=1', 'perf.async_pipeline_compile=false'] + a.set
    gl = [s.partition('=')[2].strip('\'" ').upper() for s in sets
          if s.partition('=')[0].strip() == 'display.renderer'][-1:] == ['OPENGL']
    base = os.path.join(out, 'xcache') + '/'
    env = ['XEMU_HEADLESS=1', 'XEMU_BASE_PATH=' + base] + ['XEMU_VK_DRIVER=kosmickrisp'] * a.kk + a.env
    drv = [e.split('=', 1)[1] for e in env if e.startswith('XEMU_VK_DRIVER=')]
    drv = 'OpenGL' if gl else 'KosmicKrisp' if drv and drv[-1].lower() == 'kosmickrisp' else 'MoltenVK'

    def stop(signum, frame):   # the runner kills xemu (its own session) on the way out
        raise KeyboardInterrupt
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, stop)
    os.makedirs(out, exist_ok=True)
    app, src, rc, root = os.path.abspath(a.app), '', None, ''
    try:   # the sandbox (clones, caches) goes however the run ends
        if os.path.isfile(app):   # a bare binary: into a clone of --bundle
            src, app = app, os.path.join(out, 'xemu.app')
            r = subprocess.run([os.path.join(REPO, 'scripts/refresh-clone.sh'), app, src, '--from', a.bundle],
                               capture_output=True, text=True)
            if r.returncode:
                die((r.stderr or r.stdout).strip())
        xemu = os.path.join(app, 'Contents/MacOS/xemu')
        if not os.path.isfile(xemu):
            die(f'{a.app} is neither a bundle nor an xemu binary')
        head = subprocess.run(['git', '-C', REPO, 'rev-parse', 'HEAD'], capture_output=True,
                              text=True).stdout.strip()
        ident = bd.identity(src or xemu, os.path.dirname(src))
        say(f'{a.app}: {bd.describe(ident, head)}')
        try:
            toml, pads = bd.scratch(out, sets=sets)[:2]   # HDD, EEPROM, config; muted, pads stubbed
        except subprocess.CalledProcessError:
            die('harness-config.py refused the config (a --set above)')
        os.unlink(os.path.join(out, 'in.fifo'))
        os.makedirs(base)
        lease_py = os.path.join(REPO, 'scripts/xemu_lease.py')
        cmd = [sys.executable, '-I', lease_py, 'run', '--purpose', 'nxdk_pgraph_tests',
               '--secs', str(a.timeout)]
        for e in env:
            cmd += ['--env', e]
        cmd += ['--', xemu, '-config_path', toml, '-dvd_path', '@ISO@'] + pads
        template = ' '.join(shlex.quote(c) for c in cmd).replace('@ISO@', '"{ISO}"')

        import logging
        import psutil
        import nxdk_pgraph_test_runner as ntr
        import nxdk_pgraph_test_runner._nxdk_pgraph_tester_config as tc
        import nxdk_pgraph_test_runner.emulator_output as eo
        import nxdk_pgraph_test_runner.host_profile as hp
        import nxdk_pgraph_test_runner.runner as rn
        # No GL context for the host profile (glfw.init would make this a GUI app): the output
        # dir is named statically. The runner gets the cached extract-xiso, not a download.
        hp.get_opengl_info = lambda: {'vendor': 'Apple', 'renderer': drv + '-offscreen',
                                      'version': 'n-a', 'shading_language_version': 'n-a'}
        tc.ensure_extract_xiso = lambda *_a, **_k: exiso
        if a.test:
            only = set(a.test)
            tc.NxdkPgraphTesterConfigManager.repack_with_only_test_suites = (
                lambda self, _suites: self.repack_with_only_tests(only))
        # The version and machine info are read from the output's first line on, which must be
        # xemu's: the launcher's "lease: ..." notes (an inherited variable dropped, a slot wait)
        # would leave them empty (results/__unknown_emulator__/, gl_ for a Vulkan run).
        parse = eo.parse_emulator_info
        eo.parse_emulator_info = lambda so, se: parse(so, se[next(
            (i for i, l in enumerate(se) if l.startswith('xemu')), 0):])
        ftp = []

        class Ftp(rn.FtpServer):   # its stall timer, for watch()
            def __init__(self, *args, **kw):
                super().__init__(*args, **kw)
                ftp.append(self)
        rn.FtpServer = Ftp
        logging.basicConfig(level=logging.DEBUG, filename=os.path.join(out, 'run.log'),
                            format='%(asctime)s [%(levelname)s] %(name)s: %(message)s')
        console = logging.StreamHandler()
        console.setLevel(logging.INFO)
        # (the repacker's "Target file ... not found" is its expected first miss: the ISO's
        # config sits at its fallback path)
        console.addFilter(lambda r: not r.name.startswith('python_xiso_repacker') and (
            r.levelno >= logging.WARNING or r.name.endswith('runner.runner')))
        logging.getLogger().addHandler(console)

        data = os.path.join(out, 'work', 'data')
        total = len(a.test) or sum(len(cfg['test_suites'][s]) for s in (suites or cfg['test_suites']))
        done = threading.Event()

        # Progress each minute. --stall counts from xemu's exec: a launcher still waiting for a
        # lease slot (or an owner demo) is no stall.
        def watch():
            me, last = psutil.Process(), time.time()
            while not done.wait(2):
                with contextlib.suppress(psutil.Error):
                    if any(lease_py in c.cmdline()[:3] for c in me.children()):
                        for f in ftp:
                            f.reset_activity_timer()
                if time.time() - last >= 60:
                    last, n = time.time(), len(glob.glob(os.path.join(glob.escape(data), '*.png')))
                    say(f'{n} images in ({total} tests), {last - t0:.0f} s, load {os.getloadavg()[0]:.0f}')
        load0, t0 = os.getloadavg()[0], time.time()
        say(f'{len(suites) if suites else "all"} suites, {total} tests, ISO {m["iso"]}, {drv}, '
            f'load {load0:.0f}')
        threading.Thread(target=watch, daemon=True).start()
        try:   # with debug logging on, the runner echoes xemu's output to stdout
            with open(os.path.join(out, 'xemu.log'), 'a', buffering=1) as xlog, \
                    contextlib.redirect_stdout(xlog):
                rc = ntr.entrypoint(ntr.Config(
                    work_dir=os.path.join(out, 'work'), output_dir=os.path.join(out, 'results'),
                    emulator_command=template, iso_path=iso, ftp_ip='127.0.0.1', ftp_ip_override='10.0.2.2',
                    xbox_artifact_path=r'c:\nxdk_pgraph_tests', test_failure_retries=a.retries,
                    timeout_seconds=a.timeout, stall_timeout_seconds=a.stall,
                    network_config={'config_automatic': True}, suite_allowlist=suites))
        finally:
            done.set()
        wall = time.time() - t0
        roots = glob.glob(os.path.join(glob.escape(out), 'results', '*', '*', '*', '*', 'results.json'))
        root = os.path.dirname(roots[0]) if len(roots) == 1 else ''
        got = ''
        if root:
            got = re.search(r'(?m)^GL_RENDERER: (.*)$' if gl else r'(?m)^- Driver: (.*)$',
                            open(os.path.join(root, 'machine_info.txt')).read())
            got = ('OpenGL, ' * gl + got.group(1)) if got else '?'
        info = {'rc': rc, 'wall': round(wall), 'load': [round(load0), round(os.getloadavg()[0])],
                'app': a.app, 'identity': ident, 'driver': got, 'env': env, 'sets': sets, 'suites': suites,
                'tests': a.test, 'iso': m['iso'], 'golden': m['golden'], 'root': root}
        with open(os.path.join(out, 'run_info.json'), 'w') as f:
            json.dump(info, f, indent=1)
    finally:
        if not a.keep:   # work/ (the guest's progress log, the repacked ISO) stays after a failure
            for n in ['hdd.qcow2', 'xcache'] + ['work'] * bool(rc == 0 and root) + ['xemu.app'] * bool(src):
                p = os.path.join(out, n)
                if os.path.isdir(p):
                    shutil.rmtree(p)
                elif os.path.exists(p):
                    os.unlink(p)
    if rc or not root:
        die(f'harness failure: runner rc {rc}, {len(roots)} result dirs (log: {out}/run.log)')
    if not got.startswith(drv):
        die(f'the run used {got}, not {drv}')
    res = json.load(open(os.path.join(root, 'results.json')))
    say(f'{len(res["passed"])} passed, {len(res["failed"])} failed, {len(res["flaky"])} flaky in '
        f'{wall:.0f} s, load {info["load"][0]}-{info["load"][1]}; {root}')
    for t in sorted(res['failed']):
        say(f'failed (crashed or stalled): {t}')
    if not a.no_compare:
        compare(argparse.Namespace(cache=a.cache, run=out, vs='', csv='', top=10), m)


def suite_root(path):
    if os.path.isfile(os.path.join(path, 'results.json')):
        return path
    hits = glob.glob(os.path.join(glob.escape(path), 'results', '*', '*', '*', '*', 'results.json'))
    if len(hits) != 1:
        die(f'{path}: {len(hits)} result dirs (results/<ver>/<host>/<renderer>/<gslv>/results.json)')
    return os.path.dirname(hits[0])


def images(root):
    return {f'{s}/{f[:-4]}': os.path.join(root, s, f) for s in sorted(os.listdir(root))
            if os.path.isdir(os.path.join(root, s))
            for f in sorted(os.listdir(os.path.join(root, s)))
            if f.endswith('.png') and not f.endswith('-diff.png')}


def compare(a, m):
    import numpy as np
    from PIL import Image

    def load(p):
        try:
            with Image.open(p) as im:
                return np.asarray(im.convert('RGB'), dtype=np.int16)
        except (OSError, ValueError):  # a PNG the FTP upload cut short
            return None

    def metrics(pa, pb):
        if not pb:
            return {'verdict': 'NOGOLD'}
        x, y = load(pa), load(pb)
        if x is None or y is None:
            return {'verdict': 'BAD'}
        if x.shape != y.shape:
            return {'verdict': 'SIZE'}
        d = np.abs(x - y)
        mx = d.max(axis=2)
        mse = float((d.astype(np.float64) ** 2).mean())
        r = {'px_any': int((mx > 0).sum()), 'px_gt2': int((mx > 2).sum()), 'px_gt16': int((mx > 16).sum()),
             'px_gt64': int((mx > 64).sum()), 'mad': round(float(d.mean()), 4), 'max': int(mx.max()),
             'psnr': round(10 * np.log10(255.0 ** 2 / mse), 2) if mse > 0 else 99.0}
        r['verdict'] = 'SAME' if not r['px_any'] else 'CLOSE' if r['px_gt16'] <= mx.size // 1000 else 'DIFF'
        return r

    gold = os.path.join(a.cache, 'golden', 'results')
    if not os.path.isdir(gold):
        die(f'no goldens in {a.cache}: run `pgraph-tests.py setup`')
    arms = [(os.path.basename(os.path.normpath(a.run)), suite_root(a.run))]
    if a.vs == 'upstream' or a.vs.startswith('upstream:'):
        ups = m.get('upstream', {})
        want = [k for k in ups if k.startswith(a.vs.partition(':')[2].lower())]
        if len(want) != 1:
            die(f'--vs {a.vs}: cached upstream results are {", ".join(ups) or "none"} (setup --upstream)')
        roots = glob.glob(os.path.join(glob.escape(a.cache), 'upstream', want[0], 'results', '*', '*',
                                       'vk_*', '*'))
        if len(roots) != 1:
            die(f'upstream {want[0]}: {len(roots)} vk_ result dirs')
        arms.append(('upstream', roots[0]))
    elif a.vs:
        arms.append((os.path.basename(os.path.normpath(a.vs)), suite_root(a.vs)))
    if len(arms) == 2 and arms[0][0] == arms[1][0]:
        arms = [(n + str(i), r) for i, (n, r) in enumerate(arms)]
    keys = sorted(images(arms[0][1]))
    if not keys:
        die(f'{arms[0][1]}: no images')
    golden = images(gold)
    rows, pics = {}, {}
    for name, root in arms:
        pics[name] = images(root)
        rows[name] = {k: metrics(pics[name][k], golden.get(k)) for k in keys if k in pics[name]}

    def ok(r):
        return r['verdict'] in ('SAME', 'CLOSE')
    w = max([len(k.split('/')[0]) for k in keys] + [26]) + 2
    cw = max([len(n) for n, _ in arms] + [9]) + 2
    print(f'{"suite (SAME+CLOSE/n vs HW)":{w}}' + ''.join(f'{n:>{cw}}' for n, _ in arms))
    for s in sorted({k.split('/')[0] for k in keys}) + ['TOTAL']:
        line = f'{s:{w}}'
        for n, _ in arms:
            rs = [r for k, r in rows[n].items() if s in ('TOTAL', k.split('/')[0])]
            line += (f'{sum(map(ok, rs))}/{len(rs)}' if rs else '-').rjust(cw)
        print(line)
    for n, _ in arms:
        t = collections.Counter(r['verdict'] for r in rows[n].values())
        print(f'{n}: ' + ' '.join(f'{k}={v}' for k, v in sorted(t.items())))
    if len(arms) == 2:
        (na, _), (nb, _) = arms
        both = [k for k in keys if k in rows[nb]]
        differ = 0
        for k in both:
            x, y = load(pics[na][k]), load(pics[nb][k])
            differ += x is None or y is None or not np.array_equal(x, y)
        print(f'{na} vs {nb}: {len(both) - differ} of {len(both)} images identical')
        worse, better = {}, {}
        for k in both:
            ra, rb = ok(rows[na][k]), ok(rows[nb][k])
            if ra != rb:
                (better if ra else worse).setdefault(k.split('/')[0], []).append(k.split('/')[1])
        print(f'{na} worse (DIFF vs HW where {nb} is SAME/CLOSE) / better, per suite:')
        for s in sorted(set(worse) | set(better)):
            print(f'  {s:{w}}{len(worse.get(s, [])):5d}{len(better.get(s, [])):5d}   ' + '; '.join(
                f'{lab}: ' + ', '.join(sorted(v)[:3]) for lab, v in (('worse', worse.get(s)),
                                                                     ('better', better.get(s))) if v))
        print(f'  TOTAL worse {sum(map(len, worse.values()))} better {sum(map(len, better.values()))}')
    na = arms[0][0]
    diffs = sorted((r['px_gt16'], k) for k, r in rows[na].items() if r['verdict'] == 'DIFF')[::-1][:a.top]
    if diffs:
        print(f'{na}: largest DIFFs vs HW (px_gt16, mad):')
        for g16, k in diffs:
            print(f'  {k:60} {g16:7d} {rows[na][k]["mad"]:7.2f}')
    if a.csv:
        cols = ['arm', 'suite', 'image', 'verdict', 'px_any', 'px_gt2', 'px_gt16', 'px_gt64', 'mad', 'max',
                'psnr']
        with open(a.csv, 'w', newline='') as f:
            cw = csv.DictWriter(f, fieldnames=cols, extrasaction='ignore')
            cw.writeheader()
            for n, _ in arms:
                for k, r in rows[n].items():
                    cw.writerow({'arm': n, 'suite': k.split('/')[0], 'image': k.split('/')[1], **r})


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument('--cache', default=os.environ.get('XEMU_PGRAPH_CACHE') or os.path.expanduser(
        '~/Library/Caches/xemu-pgraph-tests'), help='the download cache (default %(default)s)')
    sub = p.add_subparsers(dest='cmd', required=True)
    s = sub.add_parser('setup', parents=[common], help='fetch the venv, ISO, extract-xiso and goldens')
    s.add_argument('--iso-release', default='', metavar='TAG', help='an abaire/nxdk_pgraph_tests release')
    s.add_argument('--upstream', default='', metavar='COMMIT', help="upstream xemu's results at COMMIT")
    s.add_argument('--refresh', action='store_true', help='the latest ISO and extract-xiso; pull the goldens')
    r = sub.add_parser('run', parents=[common], help='run suites on APP, then compare with the goldens')
    r.add_argument('app', help='bundle clone or bare binary (build/qemu-system-i386)')
    r.add_argument('--out', required=True, metavar='DIR', help='the run dir (new or empty)')
    r.add_argument('--suites', default='', metavar='SET', help='relevant (default), rest, all, or a file')
    r.add_argument('--suite', action='append', default=[], metavar='NAME', help='a suite (repeatable)')
    r.add_argument('--test', action='append', default=[], metavar="'Suite::Name'",
                   help='only this test (repeatable; not with --suite or --suites)')
    r.add_argument('--kk', action='store_true', help='XEMU_VK_DRIVER=kosmickrisp')
    r.add_argument('--env', action='append', default=[], metavar='K=V',
                   help="xemu's environment (not XEMU_BASE_PATH)")
    r.add_argument('--set', action='append', default=[], metavar='TABLE.KEY=V', help='a config key')
    r.add_argument('--bundle', default=os.path.join(REPO, 'dist/xemu.app'), metavar='APP',
                   help='the bundle a bare binary runs in a clone of (default dist/xemu.app)')
    r.add_argument('--stall', type=int, default=120, help='seconds without FTP traffic (default 120)')
    r.add_argument('--timeout', type=int, default=5400, help='seconds per xemu launch (default 5400)')
    r.add_argument('--retries', type=int, default=1, help='runs of its own for a failed test (default 1)')
    r.add_argument('--keep', action='store_true', help='keep the HDD clone, caches and work files')
    r.add_argument('--no-compare', action='store_true')
    c = sub.add_parser('compare', parents=[common], help='grade a run against the goldens')
    c.add_argument('run', help='a run dir or a suite root')
    c.add_argument('--vs', default='', metavar='RUN|upstream[:COMMIT]', help='a second arm')
    c.add_argument('--csv', default='', metavar='FILE', help='per image and arm')
    c.add_argument('--top', type=int, default=10, help='largest DIFFs to list (default 10)')
    a = p.parse_args()
    a.cache = os.path.abspath(os.path.expanduser(a.cache))
    venv = os.path.join(a.cache, 'venv')
    if a.cmd == 'setup':   # needs 3.10+ for the runner
        py = sys.executable if sys.version_info >= (3, 10) else next(filter(None, (
            shutil.which(f'python3.{n}') for n in range(20, 9, -1))), None) or die('needs Python 3.10+')
        os.makedirs(a.cache, exist_ok=True)
    elif not os.path.isfile(os.path.join(venv, 'bin', 'python')):
        die(f'no venv in {a.cache}: run `pgraph-tests.py setup` first')
    else:
        py = os.path.join(venv, 'bin', 'python')
    here = a.cmd == 'setup' and py == sys.executable or os.path.realpath(sys.prefix) == os.path.realpath(venv)
    if not (here and sys.flags.isolated):   # downloads are read only by an isolated Python
        os.execv(py, [py, '-I', os.path.abspath(__file__)] + sys.argv[1:])
    mf = os.path.join(a.cache, 'manifest.json')
    m = json.load(open(mf)) if os.path.isfile(mf) else {}
    try:
        {'setup': setup, 'run': run, 'compare': compare}[a.cmd](a, m)
    except KeyboardInterrupt:   # Ctrl-C, SIGTERM, SIGHUP (run): cleaned up on the way out
        die('interrupted')


if __name__ == '__main__':
    main()
