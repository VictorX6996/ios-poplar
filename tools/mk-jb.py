#!/usr/bin/env python3
"""Pack Procursus, Sileo and ElleKit for /var/jb into one file that userland/tweaks/poplar_jb.c installs.

  mk-jb.py BOOTSTRAP.tar.zst SILEO.deb ELLEKIT.deb OUT.pack
  mk-jb.py --selftest DIRECTORY     (a small made-up pack and a list of what it holds)

The three files are other people's and stay out of the repository. Nothing in them is run here.

The pack: "POPLARJB", the length and the SHA-256 of what follows once it is no longer compressed, then an xz
file of records: mode, owner, group, length of the path, of the link's target (32 bits each) and of the data
(64), then those three; a mode of 0 ends them. The settings of xz are those Apple's libcompression writes itself.
"""
import gzip
import hashlib
import io
import lzma
import re
import stat
import struct
import sys
import tarfile
from pathlib import Path

MIRROR = 'https://apt.procurs.us'
SUITE = 'iphoneos-arm64-rootless/1800'
# Read and write another kernel's memory through a plug-in only a jailbreak has: apt installs nothing while
# that dependency is unmet.
NOT_HERE = ('shshd', 'libkrw0', 'libdimentio0')
JUNK = re.compile(r'^usr/(share/(man|doc|locale|info|gtk-doc|bash-completion|aclocal|perl5|dict)|include|lib/(pkgconfig|cmake))/.'
                  r'|\.l?a$')
STATUS = 'Library/dpkg/status'
INFO = 'Library/dpkg/info/'
HOOKS = 'usr/lib/libellekit.dylib'


class Entry:
    def __init__(self, mode, data=b'', link='', uid=0, gid=0):
        self.mode, self.data, self.link, self.uid, self.gid = mode, data, link, uid, gid


def unpacked(name, data):
    if name.endswith('.zst'):
        import zstandard
        return zstandard.ZstdDecompressor().stream_reader(io.BytesIO(data)).read()
    if name.endswith('.xz'):
        return lzma.decompress(data)
    return gzip.decompress(data) if name.endswith('.gz') else data


def deb_parts(path):
    data, at, parts = path.read_bytes(), 8, {}
    if data[:8] != b'!<arch>\n':
        raise SystemExit(f'{path} is not a package')
    while at + 60 <= len(data):
        name, size = data[at:at + 16].decode().strip().rstrip('/'), int(data[at + 48:at + 58])
        parts[name.split('.')[0]] = unpacked(name, data[at + 60:at + 60 + size])
        at += 60 + size + (size & 1)
    return parts['control'], parts['data']


def entries(tar, prefix='var/jb'):
    """What a tar has under PREFIX, by the path below it."""
    found = {}
    with tarfile.open(fileobj=io.BytesIO(tar)) as t:
        for m in t:
            path = m.name.removeprefix('./').strip('/')
            if path in ('', '.', 'var') or path == prefix:
                continue
            if '..' in path.split('/') or not path.startswith(prefix + '/'):
                raise SystemExit(f'{m.name} is not under {prefix}')
            path = path[len(prefix) + 1:]
            if m.isdir():
                found[path] = Entry(stat.S_IFDIR | m.mode & 0o7777, uid=m.uid, gid=m.gid)
            elif m.issym():
                found[path] = Entry(stat.S_IFLNK | 0o755, link=m.linkname, uid=m.uid, gid=m.gid)
            elif m.isreg():
                found[path] = Entry(stat.S_IFREG | m.mode & 0o7777, t.extractfile(m).read(), uid=m.uid, gid=m.gid)
            else:
                raise SystemExit(f'{m.name}: a kind of file that is not known here')
    return found


def add_package(tree, path):
    """A .deb unpacked into the tree and written down as installed, as dpkg would."""
    control, data = deb_parts(path)
    files = entries(data)
    with tarfile.open(fileobj=io.BytesIO(control)) as t:
        scripts = {m.name.removeprefix('./'): (m.mode, t.extractfile(m).read()) for m in t if m.isreg()}
    record = '\n'.join(line for line in scripts.pop('control')[1].decode().splitlines() if line.strip())
    name = re.search(r'^Package: (\S+)$', record, re.M)[1]
    tree.update(files)
    for script, (mode, text) in scripts.items():
        tree[f'{INFO}{name}.{script}'] = Entry(stat.S_IFREG | mode & 0o777, text)
    listed = ['/.', '/var', '/var/jb'] + ['/var/jb/' + p for p in sorted(files)]
    tree[f'{INFO}{name}.list'] = Entry(stat.S_IFREG | 0o644, ('\n'.join(listed) + '\n').encode())
    tree[STATUS].data += (record + '\nStatus: install ok installed\n\n').encode()
    return name


def without(tree, package):
    for line in tree[f'{INFO}{package}.list'].data.decode().splitlines():
        path = line.removeprefix('/var/jb/')
        if path in tree and not stat.S_ISDIR(tree[path].mode):
            del tree[path]
    for path in [p for p in tree if p.startswith(f'{INFO}{package}.')]:
        del tree[path]


def settle_status(text):
    """Without the packages that are left out, and without "firmware": a package that is only written into the
    database on the phone, which the index Sileo hands to apt does not have, so that it refuses everything."""
    kept = []
    for record in text.strip().split('\n\n'):
        if re.search(r'^Package: (\S+)$', record, re.M)[1] in NOT_HERE:
            continue
        lines = []
        for line in record.split('\n'):
            if line.startswith('Depends: '):
                needs = [n for n in line[9:].split(', ') if not re.match(r'\s*firmware\s*(\(|$)', n.split('|')[0])]
                line = 'Depends: ' + ', '.join(needs) if needs else None
            if line is not None:
                lines.append(line)
        kept.append('\n'.join(lines))
    return '\n\n'.join(kept) + '\n\n'


def build(bootstrap, sileo, ellekit):
    tree = entries(unpacked('.zst', bootstrap.read_bytes()))
    for package in NOT_HERE:
        without(tree, package)
    for path in [p for p in tree if JUNK.search(p)]:
        del tree[path]
    tree.pop('prep_bootstrap.sh')       # asks for a password in a window; what else it does poplar_jb.c does
    names = [add_package(tree, p) for p in (sileo, ellekit)]
    tree[STATUS].data = settle_status(tree[STATUS].data.decode()).encode()
    # Tweaks that link to ElleKit get the one that is known to work here, which our loader has open already.
    tree[HOOKS] = Entry(stat.S_IFLNK | 0o755, link='/poplar/lib/libellekit.dylib')
    tree['etc/apt/sources.list.d/procursus.sources'] = Entry(
        stat.S_IFREG | 0o644, f'Types: deb\nURIs: {MIRROR}\nSuites: {SUITE}\nComponents: main\n'.encode())
    # apt asks the system for certificates and is told there are none: it is given the bootstrap's own
    tree['etc/apt/apt.conf.d/10poplar.conf'] = Entry(
        stat.S_IFREG | 0o644, b'Acquire::https::CaInfo "/var/jb/etc/ssl/certs/cacert.pem";\n')
    for path in ('etc/ssl/certs/cacert.pem', 'usr/libexec/firmware', 'usr/bin/uicache', 'usr/bin/apt-get',
                 'usr/bin/dpkg', 'Applications/Sileo.app/Sileo', 'usr/lib/TweakInject'):
        if path not in tree:
            raise SystemExit(f'{path} is missing')
    if tree['Applications/Sileo.app/giveMeRoot'].mode & 0o7777 != 0o4755:
        raise SystemExit("Sileo's helper is not set-user-ID root")
    print('added', ', '.join(names))
    return tree


def with_parents(tree):
    for path in list(tree):
        while '/' in path:
            path = path.rsplit('/', 1)[0]
            tree.setdefault(path, Entry(stat.S_IFDIR | 0o755))
    return tree


def write_pack(tree, out):
    with_parents(tree)
    raw = bytearray()
    # directories first, parents before what is in them; files of a kind together, which xz likes
    order = sorted(tree, key=lambda p: (not stat.S_ISDIR(tree[p].mode), '' if stat.S_ISDIR(tree[p].mode) else
                                        p.rsplit('/', 1)[0], p))
    for path in order:
        e, name, link = tree[path], path.encode(), tree[path].link.encode()
        raw += struct.pack('<5IQ', e.mode, e.uid, e.gid, len(name), len(link), len(e.data)) + name + link + e.data
    raw += struct.pack('<5IQ', 0, 0, 0, 0, 0, 0)
    packed = lzma.compress(bytes(raw), format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC64, filters=[
        {'id': lzma.FILTER_LZMA2, 'preset': 9 | lzma.PRESET_EXTREME, 'dict_size': 1 << 23}])
    data = b'POPLARJB' + struct.pack('<Q', len(raw)) + hashlib.sha256(raw).digest() + packed
    out.write_bytes(data)
    print(f'{out}: {len(tree)} entries, {len(raw)} bytes, {len(data)} packed, SHA-256 {hashlib.sha256(data).hexdigest()}')


def selftest(where):
    where.mkdir(parents=True, exist_ok=True)
    big = b''.join(hashlib.sha256(struct.pack('<I', i)).digest() for i in range(200000)) + bytes(3 << 20)
    tree = {'bin/tool': Entry(stat.S_IFREG | 0o4755, big), 'etc/empty': Entry(stat.S_IFREG | 0o600),
            'bin/link': Entry(stat.S_IFLNK | 0o755, link='tool'), 'a b/ü.txt': Entry(stat.S_IFREG | 0o644, b'text'),
            'usr': Entry(stat.S_IFDIR | 0o700)}
    write_pack(tree, where / 'good.pack')
    (where / 'expect.txt').write_text('\n'.join(
        f'{oct(e.mode & 0o7777) if not stat.S_ISLNK(e.mode) else "-"} {hashlib.sha256(e.data).hexdigest()} {e.link or "-"} {p}'
        for p, e in sorted(tree.items())) + '\n', encoding='utf8')
    data = bytearray((where / 'good.pack').read_bytes())
    (where / 'short.pack').write_bytes(data[:len(data) // 2])
    data[20] ^= 1
    (where / 'sum.pack').write_bytes(data)
    write_pack({'../out': Entry(stat.S_IFREG | 0o644, b'x')}, where / 'path.pack')


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--selftest':
        selftest(Path(sys.argv[2]))
    elif len(sys.argv) == 5:
        write_pack(build(*map(Path, sys.argv[1:4])), Path(sys.argv[4]))
    else:
        raise SystemExit(__doc__)
