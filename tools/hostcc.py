"""
hostcc.py - compiler and linker flags for the host the translated programs are built on:
Linux (x86-64, arm64) or macOS (x86-64, arm64; X11 from XQuartz or Homebrew).

Used by translator/build.py, tools/modport.py and tools/build_xnskernel.py.
"""
import os
import platform
import shutil
import subprocess

MACOS = platform.system() == 'Darwin'
ARCH = platform.machine()


def _pkg(args):
    if not shutil.which('pkg-config'):
        return None
    r = subprocess.run(['pkg-config'] + args + ['x11'], capture_output=True, text=True)
    return r.stdout.split() if r.returncode == 0 else None


def launcher():
    """A compiler cache for the compile steps ($GVX_CC_LAUNCHER, e.g. ccache), if installed.
    It keys on the preprocessed source, the flags and the compiler, so a change in any of
    them (target architecture included) compiles afresh."""
    l = os.environ.get('GVX_CC_LAUNCHER', '').split()
    return l if l and shutil.which(l[0]) else []


def x11_cflags():
    f = _pkg(['--cflags'])
    if f is not None:
        return f
    for d in ('/opt/X11', '/opt/homebrew', '/usr/local'):
        if os.path.exists(os.path.join(d, 'include/X11/Xlib.h')):
            return ['-I', os.path.join(d, 'include')]
    return []


def x11_libs():
    f = _pkg(['--libs'])
    if f is not None:
        return f
    for d in ('/opt/X11', '/opt/homebrew', '/usr/local'):
        if any(os.path.exists(os.path.join(d, 'lib', n)) for n in ('libX11.dylib', 'libX11.so')):
            return ['-L', os.path.join(d, 'lib'), '-lX11']
    return ['-lX11']


def xau_flags():
    """Compile and link flags for libXau (x8proxy reads X authority files with it)."""
    if shutil.which('pkg-config'):
        r = subprocess.run(['pkg-config', '--cflags', '--libs', 'xau'], capture_output=True, text=True)
        if r.returncode == 0:
            return r.stdout.split()
    for d in ('/opt/X11', '/opt/homebrew/opt/libxau', '/opt/homebrew', '/usr/local/opt/libxau', '/usr/local'):
        if os.path.exists(os.path.join(d, 'include/X11/Xauth.h')):
            return ['-I', os.path.join(d, 'include'), '-L', os.path.join(d, 'lib'), '-lXau']
    return ['-lXau']


def mpfr_paths():
    """(include prefix, static libraries) for MPFR/GMP, needed for exact binary128 on macOS."""
    if not MACOS:
        return None, []
    for d in ('/opt/homebrew', '/usr/local'):
        mp = os.path.join(d, 'lib/libmpfr.a')
        gm = os.path.join(d, 'lib/libgmp.a')
        if os.path.exists(os.path.join(d, 'include/mpfr.h')) and os.path.exists(mp) and os.path.exists(gm):
            return d, [mp, gm]
    return None, []


def mpfr_cflags():
    d, libs = mpfr_paths()
    return ['-DGVX_MPFR', '-I', os.path.join(d, 'include')] if d else []


def mpfr_libs():
    return mpfr_paths()[1]


def exe_ldflags():
    """Link flags for a translated executable (modules resolve runtime symbols from it)."""
    libs = ['-lm'] + x11_libs() + mpfr_libs()
    if MACOS:
        return ['-Wl,-export_dynamic'] + libs
    q = []
    if ARCH in ('x86_64', 'AMD64'):
        # linked in, when the static library is there: a prebuilt release must not need
        # libquadmath on the user's machine
        q = ['-lquadmath']
        for cc in (os.environ.get('CC'), 'cc', 'gcc', 'clang'):
            if cc and shutil.which(cc):
                r = subprocess.run([cc, '-print-file-name=libquadmath.a'], capture_output=True, text=True)
                p = r.stdout.strip()
                if r.returncode == 0 and os.path.isabs(p) and os.path.exists(p):
                    q = [p]
                    break
    return ['-rdynamic'] + libs + q + ['-ldl']


def module_ldflags():
    """Link flags for a loadable module (.so) whose undefined symbols are the runtime's."""
    if MACOS:
        return ['-bundle', '-undefined', 'dynamic_lookup']
    return ['-shared']


def image_asm(elf_path):
    """Assembly embedding the original SPARC ELF as rt_image .. rt_image_end."""
    p = os.path.abspath(elf_path)
    if MACOS:
        return ('.section __TEXT,__const\n.p2align 6\n.globl _rt_image\n.globl _rt_image_end\n_rt_image:\n'
                f'.incbin "{p}"\n_rt_image_end:\n')
    return ('.section .rodata\n.balign 64\n.globl rt_image\n.globl rt_image_end\nrt_image:\n'
            f'.incbin "{p}"\nrt_image_end:\n.section .note.GNU-stack,"",@progbits\n')


if __name__ == '__main__':   # hostcc.py x11|xau: flags for shell scripts
    import sys
    what = sys.argv[1] if len(sys.argv) > 1 else 'x11'
    print(' '.join(x11_cflags() + x11_libs() if what == 'x11' else xau_flags()))
