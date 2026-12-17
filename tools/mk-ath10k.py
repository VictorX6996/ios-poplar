#!/usr/bin/env python3
"""Build Linux ath10k (WCN3990 SNOC) + WPA3 SAE on FreeBSD LinuxKPI headers as one kernel object.

Adapted for Sony Xperia XZ1 (poplar, MSM8998, Kryo 280 Gold = ARMv8.0) from
HeliumStudio-Dev/hackios-xnu-kernel tools/mk-ath10k.py (aa21593).

  python3 tools/mk-ath10k.py [--out build/ath10k/out/ath10k.o]

Environment: ATH10K_BUILD_DIR (default build/ath10k), ATH10K_CACHE_DIR (default <build>/cache).
Needs a macOS host with Xcode command line tools (xcrun, clang, ld, nm, otool).
The object is compiled with -mcpu=cortex-a53 (no LSE, no LDAPR) and checked for both.
"""
from pathlib import Path
import argparse
import concurrent.futures
import hashlib
import os
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
B = Path(os.environ.get('ATH10K_BUILD_DIR', str(ROOT / 'build/ath10k')))
W = ROOT / 'wifi/lx'
XNU = ROOT / 'wifi/xnu'
CACHE = Path(os.environ.get('ATH10K_CACHE_DIR', str(B / 'cache')))
SOURCES = {
    'linux': ('linux-7.0.14.tar.xz', 'https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.0.14.tar.xz',
              'de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98'),
    'freebsd': ('freebsd-15.1-src.txz', 'https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz',
                'cf5762da53fd52e1eaf0f9ceee9bf58cbe314c821031d0d9ffa76823185a89e1'),
    'hostap': ('wpa_supplicant-2.11.tar.gz', 'https://w1.fi/releases/wpa_supplicant-2.11.tar.gz',
               '912ea06f74e30a8e36fbb68064d6cdff218d8d591db0fc5d75dee6c81ac7fc0a'),
    'mbedtls': ('mbedtls-3.6.7.tar.bz2', 'https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.7/mbedtls-3.6.7.tar.bz2',
                'a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6'),
}

# strict ARMv8.0: Cortex-A53/A73 class, no LSE atomics, no LDAPR, no PAN
CPU = ['-target', 'arm64-apple-macos13.0', '-mcpu=cortex-a53', '-mkernel', '-mgeneral-regs-only', '-mno-outline-atomics',
       '-Xclang', '-target-feature', '-Xclang', '-lse', '-Xclang', '-target-feature', '-Xclang', '-lse2',
       '-Xclang', '-target-feature', '-Xclang', '-rcpc']


def run(args, **kw):
    return subprocess.run([str(x) for x in args], check=True, **kw)


def xcrun(*args):
    return subprocess.check_output(['xcrun', *args], text=True).strip()


def find_tool(*names):
    for n in names:
        try:
            p = xcrun('-find', n)
            if p:
                return p
        except Exception:
            pass
        p = shutil.which(n)
        if p:
            return p
    return None


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def compiler():
    clang = find_tool('clang')
    if not clang:
        raise RuntimeError('clang not found (xcrun -find clang)')
    cc = [clang]
    if shutil.which('ccache'):
        cc = ['ccache', clang]
    return cc


def archive(name):
    filename, url, sha = SOURCES[name]
    p = CACHE / filename
    if not p.exists():
        tmp = p.with_suffix(p.suffix + '.partial')
        run(['curl', '--fail', '--location', '--retry', '3', '--max-time', '600', url, '-o', tmp])
        tmp.replace(p)
    if sha256_file(p) != sha:
        p.unlink()
        raise RuntimeError(f'Checksum mismatch: {p}')
    return p


def extract(name, strip=1, members=(), patches=()):
    p = archive(name)
    out = B / name
    stamp = SOURCES[name][2] + repr((strip, members)) + hashlib.sha256(b''.join(q.read_bytes() for q in patches)).hexdigest()
    if (out / '.source').exists() and (out / '.source').read_text() == stamp:
        return out
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    run(['tar', '-xf', p, '-C', out, f'--strip-components={strip}', *members])
    for patch in patches:
        run(['patch', '-s', '--no-backup-if-mismatch', '-d', out, '-p1', '-i', patch])
    (out / '.source').write_text(stamp)
    return out


def compile_all(jobs):
    def compile_one(job):
        source, obj, flags = job
        command = [*flags, '-MMD', '-MF', str(obj) + '.d', '-c', source, '-o', obj]
        record = obj.with_suffix('.command')
        if obj.exists() and record.exists() and record.read_text() == shlex.join(map(str, command)):
            deps = Path(str(obj) + '.d').read_text().replace('\\\n', ' ').split(':', 1)[1].split()
            if all(Path(p).exists() and Path(p).stat().st_mtime <= obj.stat().st_mtime for p in deps):
                return None
        result = subprocess.run(list(map(str, command)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        obj.with_suffix('.err').write_bytes(result.stdout)
        if result.returncode:
            obj.unlink(missing_ok=True)
            return f'{source}:\n{result.stdout.decode(errors="replace")}'
        record.write_text(shlex.join(map(str, command)))
        return None
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(2, os.cpu_count() or 2)) as pool:
        errors = [e for e in pool.map(compile_one, jobs) if e]
    if errors:
        # like make -k: every failing file is reported in one run
        raise RuntimeError('\n'.join(errors))


def sae_build():
    h, m = extract('hostap'), extract('mbedtls')
    out = B / 'sae-kernel'
    out.mkdir(parents=True, exist_ok=True)
    sdk = xcrun('--sdk', 'macosx', '--show-sdk-path')
    flags = compiler() + CPU
    flags += ['-O2', '-g', '-std=gnu11', '-fno-strict-aliasing', '-DCONFIG_SAE', '-DCONFIG_ECC',
              '-DCONFIG_NO_STDOUT_DEBUG', '-DCONFIG_NO_WPA_MSG', '-DCONFIG_NO_RANDOM_POOL',
              f'-DMBEDTLS_CONFIG_FILE="{W}/sae/mbedtls_config.h"', '-include', str(W / 'sae/platform.h'),
              '-isysroot', sdk, '-ffreestanding', '-fno-builtin', '-D_FORTIFY_SOURCE=0',
              f'-DLX_HAKIOS_LX_H="{XNU}/bsd/sys/poplar_lx.h"']
    flags += [f'-I{p}' for p in [W / 'sae', h / 'src', h / 'src/utils', m / 'include', m / 'library']]
    files = [m / 'library' / f'{n}.c' for n in
             'bignum bignum_core bignum_mod bignum_mod_raw constant_time ecp ecp_curves platform platform_util sha256 aes cipher cipher_wrap cmac'.split()]
    files += [h / 'src' / f'{n}.c' for n in
              'common/sae common/dragonfly crypto/sha256 crypto/sha256-prf crypto/sha256-kdf utils/wpabuf'.split()]
    files += [W / 'sae' / f'{n}.c' for n in 'platform crypto sae'.split()]
    jobs = [(p, out / f'{i}-{p.stem}.o', flags) for i, p in enumerate(files)]
    compile_all(jobs)
    return [obj for _, obj, _ in jobs]


def opt_headers(src):
    names = set()
    pat = re.compile(r'\bopt_[a-z0-9_]+\.h\b')
    for dirpath, _, files in os.walk(src):
        for fn in files:
            if fn.endswith(('.c', '.h', '.S', '.m')):
                try:
                    with open(os.path.join(dirpath, fn), 'r', encoding='utf-8', errors='replace') as f:
                        names.update(pat.findall(f.read()))
                except OSError:
                    pass
    return names


def driver_build():
    parts = 'compat/linuxkpi sys arm64/include net net80211 netinet netinet6 vm kern tools libkern ddb security fs/pseudofs crypto opencrypto geom bsm isa cam rpc xdr x86/include ofed/include dev/pci dev/ofw dev/fdt dev/acpica dev/usb dev/iicbus dev/backlight contrib/ck/include contrib/dev/acpica/include contrib/libnv'.split()
    patch_files = sorted((W / 'patches').glob('*.patch'))
    f = extract('freebsd', 2, ['usr/src/COPYRIGHT', *[f'usr/src/sys/{p}' for p in parts]], patch_files)
    s, gen = f / 'sys', B / 'gen'
    # FreeBSD picks LSE or load/store-exclusive atomics at run time (lse_supported); both are compiled in.
    # This phone has no LSE: make the choice constant so the LSE variants are never emitted.
    atomic_h = s / 'arm64/include/atomic.h'
    text = atomic_h.read_text()
    if '#define\t_ATOMIC_LSE_SUPPORTED\tlse_supported' in text:
        atomic_h.write_text(text.replace('#define\t_ATOMIC_LSE_SUPPORTED\tlse_supported', '#define\t_ATOMIC_LSE_SUPPORTED\t0'))
    gen.mkdir(parents=True, exist_ok=True)
    if not (gen / 'machine').exists():
        (gen / 'machine').symlink_to(s / 'arm64/include')
    awk = find_tool('awk') or 'awk'
    for p in 'kern/device_if.m kern/bus_if.m dev/pci/pci_if.m dev/pci/pci_iov_if.m dev/pci/pcib_if.m dev/iicbus/iicbus_if.m dev/iicbus/iicbb_if.m dev/backlight/backlight_if.m dev/usb/usb_if.m dev/ofw/ofw_bus_if.m'.split():
        run([awk, '-f', s / 'tools/makeobjops.awk', s / p, '-h'], cwd=gen)
    for mode in 'hpq':
        run([awk, '-f', s / 'tools/vnode_if.awk', s / 'kern/vnode_if.src', f'-{mode}'], cwd=gen)
    for name in sorted(opt_headers(s) | {'lkpi_iic_if.h'}):
        (gen / name).touch()
    (gen / 'opt_global.h').write_text('#define SMP 1\n')
    (gen / 'opt_inet.h').write_text('#define INET 1\n#define INET6 1\n')
    (gen / 'opt_inet6.h').write_text('#define INET6 1\n')
    linux = extract('linux', 5, ['linux-7.0.14/drivers/net/wireless/ath/ath10k',
                                 'linux-7.0.14/drivers/net/wireless/ath/regd.c',
                                 'linux-7.0.14/drivers/net/wireless/ath/regd.h',
                                 'linux-7.0.14/drivers/net/wireless/ath/regd_common.h',
                                 'linux-7.0.14/drivers/net/wireless/ath/dfs_pattern_detector.h',
                                 'linux-7.0.14/drivers/net/wireless/ath/spectral_common.h',
                                 'linux-7.0.14/drivers/net/wireless/ath/ath.h'], [W / 'ath10k/patches/icnss-bootstrap.patch'])
    objdir = B / 'obj'
    objdir.mkdir(parents=True, exist_ok=True)
    flags = compiler() + CPU + ['-fno-builtin', '-fno-common', '-ffreestanding', '-fno-strict-aliasing',
        '-funsigned-char', '-nostdinc', '-std=gnu17', '-O2', '-g', '-w', '-D__FreeBSD__=15', '-D_KERNEL',
        '-DKLD_MODULE', '-DHAVE_KERNEL_OPTION_HEADERS', '-include', str(gen / 'opt_global.h'),
        '-include', str(s / 'compat/linuxkpi/common/include/linux/kconfig.h'), '-DLINUXKPI_VERSION=70000', '-U__APPLE__',
        '-include', str(W / 'include/lx_prelude.h'), '-include', str(W / 'ath10k/include/ath10k_prelude.h'),
        '-DCONFIG_ATH10K_SNOC', '-DCONFIG_ATH10K_DEBUG', '-DLX_HAVE_SAE', '-DKBUILD_MODNAME="ath10k"',
        f'-DLX_HAKIOS_LX_H="{XNU}/bsd/sys/poplar_lx.h"', f'-DLX_HAKIOS_QMI_H="{XNU}/bsd/sys/poplar_qmi.h"']
    flags += [f'-I{p}' for p in [W / 'ath10k/include', W / 'include', W / 'src', W / 'sae', XNU / 'bsd/sys', gen, s,
              s / 'contrib/ck/include', s / 'compat/linuxkpi/common/include', s / 'compat/linuxkpi/dummy/include',
              linux / 'ath10k', linux]]
    files = [linux / 'ath10k' / f'{n}.c' for n in
             'core ce hw htc htt htt_rx htt_tx mac wmi wmi-tlv bmi p2p swap txrx snoc qmi qmi_wlfw_v01 debug'.split()]
    files += [linux / 'regd.c', W / 'ath10k/host.c', *[W / 'src' / f'{n}.c' for n in 'lx_base lx_80211 lx_wpa'.split()]]
    table = []
    for i in range(256):
        value = i
        for _ in range(8):
            value = (value >> 1) ^ (0xedb88320 if value & 1 else 0)
        table.append(str(value))
    (gen / 'crc.c').write_text('const unsigned crc32_tab[256]={' + ','.join(table) + '};\n')
    files.append(gen / 'crc.c')
    jobs = [(p, objdir / f'{i}-{p.stem}.o', flags) for i, p in enumerate(files)]
    compile_all(jobs)
    return [obj for _, obj, _ in jobs]


LSE = re.compile(r'\b(cas|casp|swp|ldadd|ldclr|ldeor|ldset|ldsmax|ldsmin|ldumax|ldumin|stadd|stclr|steor|stset|ldapr)(a|l|al)?(b|h)?\b')


def check_armv80(obj):
    """No ARMv8.1 LSE atomics and no ARMv8.3 LDAPR in the object (Kryo 280 is ARMv8.0)."""
    tool = find_tool('llvm-objdump', 'objdump')
    text = None
    cmd = [tool or 'objdump']
    if tool:
        try:
            cmd = [tool, '-d', '--no-show-raw-insn', obj]
            text = subprocess.check_output([str(x) for x in cmd], text=True, errors='replace')
        except Exception:
            text = None
    if text is None:
        cmd = [find_tool('otool') or 'otool', '-tvV', obj]
        text = subprocess.check_output([str(x) for x in cmd], text=True, errors='replace')
    bad = []
    for line in text.splitlines():
        parts = line.split()
        for tok in parts:
            if LSE.fullmatch(tok):
                bad.append(line.strip())
                break
    if bad:
        raise RuntimeError('ARMv8.1+ instructions in %s (first 20):\n' % Path(obj).name + '\n'.join(bad[:20]))
    print('%s: no LSE/LDAPR instructions (%s)' % (Path(obj).name, Path(cmd[0]).name))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out', default=str(B / 'out/ath10k.o'))
    args = parser.parse_args()
    CACHE.mkdir(parents=True, exist_ok=True)
    objects = driver_build()
    crypto = sae_build()
    bad_objects = []
    for o in [*objects, *crypto]:
        try:
            check_armv80(o)
        except RuntimeError as e:
            bad_objects.append(str(e))
    if bad_objects:
        raise RuntimeError('\n'.join(bad_objects))
    out_o = Path(args.out).resolve()
    out_o.parent.mkdir(parents=True, exist_ok=True)
    tmp = B / 'out'
    tmp.mkdir(parents=True, exist_ok=True)
    ld = find_tool('ld')
    nm = find_tool('nm')
    run([ld, '-r', '-arch', 'arm64', *objects, *crypto, '-o', tmp / 'all.o'])
    symbols = subprocess.check_output([nm, '-u', str(tmp / 'all.o')], text=True).split()
    libc = 'memcmp memcpy memmove memset strcmp strncmp strlen strnlen strchr strrchr strlcpy strlcat bzero snprintf vsnprintf __stack_chk_fail __stack_chk_guard'.split()
    libc_n = [n.lstrip('_') for n in libc]
    missing = [x for x in symbols if x.lstrip('_') not in libc_n and not x.startswith(('_lx_os_', '_qmi_', '_hakios_qmi_', 'section$'))]
    if missing:
        raise RuntimeError(f'Undefined symbols (no success stubs are generated): {missing}')
    (tmp / 'exported.txt').write_text('_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n')
    run([ld, '-r', '-arch', 'arm64', '-exported_symbols_list', tmp / 'exported.txt', tmp / 'all.o', '-o', out_o])
    check_armv80(out_o)
    print(out_o, out_o.stat().st_size, 'bytes')


if __name__ == '__main__':
    try:
        main()
    except Exception as e:
        print('mk-ath10k:', e, file=sys.stderr)
        sys.exit(1)
