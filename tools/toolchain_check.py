#!/usr/bin/env python3
"""Check the firmware build toolchain on this Mac against its published references.

    /usr/bin/python3 -I tools/toolchain_check.py [--idf ~/esp/esp-idf-v4.3] [--online]

What it checks, for the IDF checkout given:
  1. the checkout sits exactly on a release tag, and every tracked file in it
     and in its submodules hashes to what that commit records;
     with --online, that the tag on github.com/espressif/esp-idf is the same commit
  2. the downloaded compiler and ULP archives in ~/.espressif/dist have the
     SHA-256 that this IDF's tools/tools.json lists
  3. the installed tools are file-for-file what those archives unpack to
  4. every file of every package in the IDF Python environment matches the
     hash in the package's own RECORD, and which .pth files are present

It reads only. It exits 1 if anything fails. See docs/BUILD.md.
"""
import argparse, base64, csv, glob, hashlib, json, os, platform, subprocess, sys, tarfile, tempfile

HOME = os.path.expanduser('~')
ESPRESSIF = os.path.join(HOME, '.espressif')
TOOLS = ('xtensa-esp32-elf', 'esp32ulp-elf')
fails = []


def say(ok, text):
    print(('  ok    ' if ok else '  FAIL  ') + text)
    if not ok:
        fails.append(text)


def git(repo, *args):
    return subprocess.run(('git', '-C', repo) + args, capture_output=True, text=True).stdout.strip()


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def rehash_repo(repo):
    """Count tracked files whose content is not the blob the index names."""
    bad, n = [], 0
    if subprocess.run(('git', '-C', repo, 'diff', '--cached', '--quiet', 'HEAD')).returncode:
        bad.append('(index differs from HEAD)')
    for line in git(repo, 'ls-files', '-s').splitlines():
        meta, path = line.split('\t', 1)
        mode, blob, _ = meta.split()
        if mode == '160000':
            continue
        full = os.path.join(repo, path)
        try:
            data = os.readlink(full).encode() if mode == '120000' else open(full, 'rb').read()
        except OSError:
            bad.append(path + ' (missing)')
            continue
        n += 1
        if hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest() != blob:
            bad.append(path)
    return n, bad


def tree(root):
    out = {}
    for d, _, files in os.walk(root):
        for f in files:
            if f == '.DS_Store':
                continue
            p = os.path.join(d, f)
            out[os.path.relpath(p, root)] = ('link ' + os.readlink(p)) if os.path.islink(p) else sha256(p)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--idf', default=os.path.join(HOME, 'esp', 'esp-idf-v4.3'))
    ap.add_argument('--online', action='store_true', help='also compare the tag with GitHub')
    a = ap.parse_args()
    idf = os.path.expanduser(a.idf)

    print('IDF checkout', idf.replace(HOME, '~'))
    head = git(idf, 'rev-parse', 'HEAD')
    tag = git(idf, 'describe', '--tags', '--exact-match')
    say(bool(tag), 'on a release tag: %s (%s)' % (tag or 'none', head[:12]))
    say('github.com/espressif/esp-idf' in git(idf, 'remote', 'get-url', 'origin'), 'origin is espressif/esp-idf')
    if a.online and tag:
        remote = git(idf, 'ls-remote', 'origin', 'refs/tags/%s^{}' % tag).split('\t')[0]
        say(remote == head, 'GitHub has %s at the same commit' % tag)
    untracked = [l for l in git(idf, 'status', '--porcelain', '--ignored').splitlines()
                 if l[:2] in ('??', '!!') and not l.endswith(('.DS_Store', '.pyc', '__pycache__/'))]
    say(not untracked, 'no untracked or ignored files' + (': ' + ', '.join(untracked[:5]) if untracked else ''))
    repos = [idf] + [os.path.join(idf, l.split()[1]) for l in
                     git(idf, 'submodule', 'status', '--recursive').splitlines()]
    total, bad = 0, []
    for r in repos:
        n, b = rehash_repo(r)
        total += n
        bad += [os.path.relpath(os.path.join(r, x), idf) for x in b]
    say(not bad, '%d tracked files in %d repositories match their commit' % (total, len(repos))
        + (': ' + ', '.join(bad[:8]) if bad else ''))

    print('Tools')
    doc = json.load(open(os.path.join(idf, 'tools', 'tools.json')))
    plats = ('macos-arm64', 'macos') if platform.machine() == 'arm64' else ('macos',)
    for name in TOOLS:
        t = next(x for x in doc['tools'] if x['name'] == name)
        v = next(x for x in t['versions'] if x.get('status') == 'recommended')
        d = next(v[p] for p in plats if p in v)
        arch = os.path.join(ESPRESSIF, 'dist', os.path.basename(d['url']))
        inst = os.path.join(ESPRESSIF, 'tools', name, v['name'])
        if not os.path.exists(arch):
            say(False, '%s %s: archive missing from ~/.espressif/dist' % (name, v['name']))
            continue
        good = sha256(arch) == d['sha256']
        say(good, '%s %s: archive sha256 %s' % (name, v['name'], d['sha256']))
        if not good:
            continue
        with tempfile.TemporaryDirectory() as tmp:
            with tarfile.open(arch) as tf:
                tf.extractall(tmp)
            want, have = tree(tmp), tree(inst)
        diff = sorted(k for k in set(want) | set(have) if want.get(k) != have.get(k))
        say(not diff, '%s: %d installed files identical to the archive' % (name, len(have))
            + (': ' + ', '.join(diff[:8]) if diff else ''))

    ver = '.'.join(tag.lstrip('v').split('.')[:2]) if tag else '?'
    envs = glob.glob(os.path.join(ESPRESSIF, 'python_env', 'idf%s_py*_env' % ver))
    print('Python environment', (envs[0].replace(HOME, '~') if envs else 'not found'))
    if not envs:
        say(False, 'no Python environment for IDF ' + ver)
    for env in envs[:1]:
        print('        interpreter ->', os.path.realpath(os.path.join(env, 'bin', 'python')))
        sp = glob.glob(os.path.join(env, 'lib', 'python*', 'site-packages'))[0]
        n, bad, norec = 0, [], []
        for di in sorted(glob.glob(os.path.join(sp, '*.dist-info'))):
            rec = os.path.join(di, 'RECORD')
            if not os.path.exists(rec):
                norec.append(os.path.basename(di))
                continue
            for row in csv.reader(open(rec)):
                if len(row) < 2 or not row[1] or row[0].endswith('.pyc'):
                    continue
                fp = os.path.normpath(os.path.join(sp, row[0]))
                alg, val = row[1].split('=', 1)
                try:
                    got = base64.urlsafe_b64encode(hashlib.new(alg, open(fp, 'rb').read()).digest()).rstrip(b'=').decode()
                except OSError:
                    got = None
                n += 1
                if got != val:
                    bad.append(row[0])
        say(not bad and not norec, '%d package files match their RECORD' % n
            + (': ' + ', '.join((bad + norec)[:8]) if bad or norec else ''))
        print('        .pth files:', ', '.join(sorted(os.path.basename(p) for p in glob.glob(os.path.join(sp, '*.pth')))) or 'none')

    print('Host tools (not verified, listed for the record)')
    for cmd in (('cmake', '--version'), ('ninja', '--version')):
        r = subprocess.run(cmd, capture_output=True, text=True)
        print('        %s: %s' % (cmd[0], (r.stdout.splitlines() or ['not found'])[0]))

    print('\n%s' % ('ALL CHECKS PASSED' if not fails else '%d CHECK(S) FAILED' % len(fails)))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
