#!/usr/bin/env python3
"""
mockinstall.py - faithful re-enactment of Xerox XIST (the XSoft Installation and
System administration Tool) for GlobalView for X on Solaris, writing into a
mock root directory instead of a live Solaris system.

It mirrors the shell pipeline XIST runs after the GUI collects choices:

  xist -> makesystemctrl -> xistgui(ipmain) -> IPinstall.csh
       -> gvconfig.common (addids, timezone)            [GVX install only]
       -> inst_expand_dependencies | inst_lookup_modules -> /tmp/install.list
       -> installdriver -> createdir.common  (directory skeleton, links, tstamp)
                        -> per line: prescript, cp -p, chown, chgrp, chmod, postscript
       -> copylicensefile.csh, systemversion language, standalone 'U' switch,
          USEL WorkstationProfile swap

Every absolute path the scripts touch ("/XSoft/...", "/opt/...", "/etc/...",
"/kernel/drv/...", "/tmp/...") is redirected under --root.  Symlinks that the
real installer created with absolute targets are created relative so the tree
is self-contained.  Ownership uses the real numeric ids (xwssysu/xwssysg are
26784 per addids.solaris).  Everything is logged to
<root>/opt/XSoft/logs/mockinstall.log.

SPARC helper binaries the installer executes (XIST/test.o for the license
timestamp) are run as statically translated native binaries supplied with
--sparc-tools (see translator/).
"""
import argparse, os, sys, shutil, stat, subprocess, time, re, glob

UIDS = {'root': 0, 'bin': 2, 'sys': 3, 'xwssysu': 26784}
GIDS = {'root': 0, 'other': 1, 'bin': 2, 'sys': 3, 'staff': 10, 'xwssysg': 26784}
XSOFTDIR, GVXDIR, XNSDIR, SDSDIR = 'XSoft', 'GVX', 'Comm', 'SDS'


class Installer:
    def __init__(self, root, sparc_tools, uname_r, log):
        self.root = os.path.abspath(root)
        self.sparc_tools = sparc_tools
        self.uname_r = uname_r
        self.logf = log
        self.tmp = self.r('/tmp')
        os.makedirs(self.tmp, exist_ok=True)

    # ------------------------------------------------------------ utilities
    def log(self, msg):
        line = time.strftime('%H:%M:%S ') + msg
        print(line)
        self.logf.write(line + '\n')
        self.logf.flush()

    def r(self, p):
        """Map an absolute guest path to the mock root."""
        assert p.startswith('/'), p
        return self.root + p

    def resolve(self, p):
        """Resolve guest path following symlinks inside the mock root."""
        parts = [x for x in p.split('/') if x]
        cur = ''
        hops = 0
        i = 0
        while i < len(parts):
            nxt = cur + '/' + parts[i]
            hp = self.r(nxt)
            if os.path.islink(hp):
                hops += 1
                if hops > 40:
                    raise RuntimeError('symlink loop ' + p)
                tgt = os.readlink(hp)
                if tgt.startswith('/'):
                    base = tgt
                else:
                    base = os.path.normpath(os.path.join(os.path.dirname(nxt), tgt))
                parts = [x for x in base.split('/') if x] + parts[i + 1:]
                cur = ''
                i = 0
                continue
            cur = nxt
            i += 1
        return cur or '/'

    def exists(self, p):
        return os.path.exists(self.r(self.resolve(p)))

    def isdir(self, p):
        return os.path.isdir(self.r(self.resolve(p)))

    def H(self, p):
        """Host path for guest path, following guest symlinks."""
        return self.r(self.resolve(p))

    def symlink(self, target, linkname):
        """ln -s target linkname, target as the installer wrote it (absolute)."""
        hl = self.r(linkname)
        os.makedirs(os.path.dirname(hl), exist_ok=True)
        if target.startswith('/'):
            # relative to the link's *real* directory (the parent may be reached via /XSoft)
            rel = os.path.relpath(self.H(target) if self.exists(target) else self.r(target),
                                  os.path.realpath(os.path.dirname(hl)))
        else:
            rel = target
        if os.path.lexists(hl):
            return
        os.symlink(rel, hl)
        self.log(f'  ln -s {target} {linkname}')

    def chown(self, p, owner=None, group=None):
        hp = self.H(p)
        uid = UIDS.get(owner, -1) if owner not in (None, '-') else -1
        gid = GIDS.get(group, -1) if group not in (None, '-') else -1
        try:
            os.chown(hp, uid, gid, follow_symlinks=True)
        except PermissionError:
            self.log(f'  (warn) cannot chown {p}')

    def chmod(self, p, mode):
        os.chmod(self.H(p), int(str(mode), 8))

    def mkdir_p(self, p):
        os.makedirs(self.H(p), exist_ok=True)

    def cp_p(self, src, dst_dir):
        dst = os.path.join(self.H(dst_dir), os.path.basename(src))
        if os.path.isdir(src):
            shutil.copytree(src, dst, symlinks=True, dirs_exist_ok=True)
        else:
            shutil.copy2(src, dst)
        return dst

    def cp_rp_contents(self, src_dir, dst_dir):
        for name in sorted(os.listdir(src_dir)):
            self.cp_p(os.path.join(src_dir, name), dst_dir)

    def tree_chown_chmod(self, p, owner, group, mode):
        hp = self.H(p)
        for dp, dns, fns in os.walk(hp):
            for n in [dp] + [os.path.join(dp, f) for f in fns]:
                try:
                    os.chown(n, UIDS[owner], GIDS[group])
                except PermissionError:
                    pass
                os.chmod(n, int(mode, 8))

    # --------------------------------------------------------- session files
    def write_tmp(self, name, text):
        with open(os.path.join(self.tmp, name), 'w') as f:
            f.write(text)

    def read_cfg(self, key):
        try:
            for line in open(os.path.join(self.tmp, 'config.dat')):
                k, _, v = line.rstrip('\n').partition(':')
                if k == key:
                    return v
        except FileNotFoundError:
            pass
        return None

    # ------------------------------------------------------------ XIST steps
    def begin_session(self, installdir, family, config_lines, mode_type='net'):
        """What xist + makesystemctrl + the GUI leave behind in /tmp."""
        self.installdir = os.path.abspath(installdir)
        self.xist = os.path.join(self.installdir, 'XIST')
        self.cf = os.path.join(self.installdir, 'controlfiles')
        self.family = family
        self.write_tmp('gvlocs', ' setenv XSOFTDIR XSoft \n setenv GVXDIR GVX \n'
                       ' setenv XNSDIR Comm \n setenv SDSDIR SDS \n')
        self.write_tmp('mode.dat', f'location:{self.installdir}\nhost:<local_host>\n'
                       f'xsoft:<NONE>\ntype:{mode_type}\n')
        self.write_tmp('app.dat', f'family: {family}\n')
        self.write_tmp('config.dat', ''.join(l + '\n' for l in config_lines))
        self.write_tmp('install.dat', '')
        self.log(f'== XIST session: family={family} installdir={self.installdir}')
        for l in config_lines:
            self.log(f'   config.dat  {l}')

    def media_ctrl(self, key):
        for line in open(os.path.join(self.cf, 'media.ctrl')):
            k, _, v = line.partition(':')
            if k.strip() == key:
                return v.strip()
        return None

    def add_install_dat(self, line):
        with open(os.path.join(self.tmp, 'install.dat'), 'a') as f:
            f.write(line + '\n')

    def expand_and_lookup(self):
        """inst_expand_dependencies | inst_lookup_modules (same awk semantics)."""
        deps = {}
        order = []
        for line in open(os.path.join(self.cf, 'moduledepends')):
            f = line.split()
            if len(f) < 2:
                continue
            deps.setdefault(f[0], []).append(f[1])
        params = {}
        for line in open(os.path.join(self.cf, 'moduleparams')):
            f = line.split()
            if len(f) >= 3 and f[2] not in params:
                params[f[2]] = line.rstrip('\n')
        seen = set()
        out_tags = []
        for line in open(os.path.join(self.tmp, 'install.dat')):
            f = line.split()
            if len(f) < 2:
                continue
            tag = f[1].replace('*', '')
            for t in [tag] + deps.get(tag, []):
                if t not in seen:
                    seen.add(t)
                    out_tags.append(t)
        lst = [params[t] for t in out_tags if t in params]
        with open(os.path.join(self.tmp, 'install.list'), 'w') as f:
            f.write(''.join(l + '\n' for l in lst))
        total = sum(int(l.split()[11]) for l in lst if len(l.split()) >= 12)
        self.log(f'  dependency expansion: {len(out_tags)} tags -> {len(lst)} install.list lines, {total} KB')
        return lst

    def run_sparc_tool(self, name, path):
        exe = os.path.join(self.sparc_tools, name)
        if not os.path.exists(exe):
            raise SystemExit(f'translated SPARC tool {name} missing at {exe} (build translator first)')
        out = subprocess.run([exe], capture_output=True, text=True,
                             env=dict(os.environ, GVX_ROOT=self.root))
        self.log(f'  ran translated SPARC binary XIST/{name} (from {path}): rc={out.returncode}')
        return out.stdout

    # createdir.common -------------------------------------------------------
    def createdir(self, mode, family):
        xsofttop = '/opt/XSoft' if self.exists('/opt/XSoft') else None
        if xsofttop is None:
            tl = self.read_cfg('toplevel')
            xsofttop = os.path.dirname(tl)
        self.log(f'  createdir.common -{mode} {family} (xsofttop={xsofttop})')
        X = '/' + XSOFTDIR
        params = []
        if family == 'GVX':
            t = self.read_cfg('toplevel'); a = self.read_cfg('appls'); d = self.read_cfg('desktops')
            b = self.read_cfg('bin'); x = self.read_cfg('xnsloc')
            ls1 = ls2 = 'ignore'; lsdir = '-'
            if not self.exists('/opt/XSoft/License'):
                if self.exists('/xws/license'):
                    ls1, lsdir = 'lnk', '/xws/license'
                else:
                    ls1, ls2 = 'dir', 'lnk'
                    os.makedirs(self.r('/xws'), exist_ok=True)
            ms1 = ms2 = 'ignore'
            il = os.path.join(self.tmp, 'install.list')
            if os.path.exists(il) and 'tag-Link_To_Mastersoft_Word_For_Word=K' in open(il).read():
                ms1, ms2 = 'dir', 'lnk'
            dbcs = 'ignore'
            if os.path.exists(il) and 'tag-Database_Common_Software' in open(il).read():
                dbcs = 'dir'
            psdir = '/xws/system/printing' if self.exists('/xws/system/printing') else '-'
            params = [
                ('root', 'staff', '775', 'dir', X, xsofttop),
                ('root', 'staff', '775', 'dir', X + '/bin', '-'),
                ('root', 'staff', '775', 'dir', X + '/lib', '-'),
                ('root', 'staff', '775', 'dir', X + '/man', '-'),
                ('root', 'staff', '777', 'dir', X + '/logs', '-'),
                ('xwssysu', 'xwssysg', '775', ls1, X + '/License', lsdir),
                ('xwssysu', 'xwssysg', '775', ls2, '/xws/license', xsofttop + '/License'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX', t),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/system', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/system/bin', b),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/system/bwsdata', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/system/messages', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/system/printing', psdir),
                ('xwssysu', 'xwssysg', '777', 'dir', X + '/GVX/newAppls', a),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/desktops', d),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/desktops/A', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/bin', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/misc', '-'),
                ('xwssysu', 'xwssysg', '775', 'dir', X + '/GVX/man', '-'),
                ('xwssysu', 'xwssysg', '775', ms1, X + '/GVX/msfilters', '-'),
                ('xwssysu', 'xwssysg', '775', ms2, '/wfw', t + '/msfilters'),
                ('xwssysu', 'xwssysg', '775', dbcs, X + '/GVX/dbcs', '-'),
                ('xwssysu', 'xwssysg', '775', 'tstamp', X + '/GVX/system/timestamp.tmp', '-'),
                ('root', 'staff', '775', 'dir', X + '/Comm', x),
                ('root', 'staff', '775', 'dir', X + '/Comm/bin', '-'),
                ('root', 'staff', '775', 'dir', X + '/Comm/misc', '-'),
                ('xwssysu', 'xwssysg', '775', 'lnk', X + '/bin/gvx', t + '/bin/gvx'),
                ('root', 'sys', '775', 'lnk', X + '/bin/xnstime', x + '/bin/xnstime'),
            ]
        elif family == 'LicenseServer':
            t = self.read_cfg('toplevel')
            ls1 = ls2 = 'ignore'; lss = '-'
            if not self.exists('/opt/XSoft/License'):
                if self.exists('/xws/license'):
                    ls1, lss = 'lnk', '/xws/license'
                else:
                    ls1, ls2, lss = 'dir', 'lnk', t
            params = [('xwssysu', 'xwssysg', '775', 'dir', X, xsofttop),
                      ('xwssysu', 'xwssysg', '775', ls1, X + '/License', lss),
                      ('xwssysu', 'xwssysg', '775', ls2, '/xws/license', lss)]
        elif family == 'OnlineHelp':
            g = self.read_cfg('gvxEntry'); s = self.read_cfg('sdsEntry')
            params = [('xwssysu', 'xwssysg', '775', 'dir', X, xsofttop),
                      ('xwssysu', 'xwssysg', '775', 'dir', X + '/online', g),
                      ('xwssysu', 'xwssysg', '775', 'lnk', '/online', g)]
            if 'sdsCell' in (self.read_cfg('config') or '').split():
                params += [('xwssysu', 'xwssysg', '775', 'dir', X + '/nal', s),
                           ('xwssysu', 'xwssysg', '775', 'lnk', '/nal', s),
                           ('xwssysu', 'xwssysg', '775', 'dir', '/nal', s),
                           ('xwssysu', 'xwssysg', '775', 'dir', '/nal/data', '-')]
        elif family == 'SDS':
            mch = '/xws/svc/MCH' if self.exists('/xws/svc/MCH') else '-'
            sds = self.read_cfg('sdsloc'); scsxroot = self.read_cfg('scsxroot') or '/scsx'
            xnsroot = self.read_cfg('fsvol') or '/XNSfileServers'; scsxxns = os.path.dirname(scsxroot)
            params = [('root', 'staff', '775', 'dir', X + '/SDS', sds),
                      ('root', 'staff', '775', 'dir', X + '/SDS/bin', '-'),
                      ('xwssysu', 'xwssysg', '775', 'dir', X + '/SDS/system', '-'),
                      ('xwssysu', 'xwssysg', '775', 'dir', X + '/SDS/system/MCH', mch)]
            if 'fsCell' in (self.read_cfg('config') or ''):
              params += [
                      ('root', '-', '755', 'dir', X + '/SDS/scsx', scsxroot),
                      ('root', '-', '755', 'dir', '/scsx', scsxroot)]
              for sub in ['bs5800', 'bs5800/adm', 'bs5800/adm/perm']:
                params.append(('root', '-', '755', 'dir', '/scsx/' + sub, '-'))
              params.append(('root', '-', '755', 'dir', '/etc/perms', '/scsx/bs5800/adm/perm'))
              for sub in ['adm/cmds', 'adm/cmds/INST', 'adm/cmds/ROOT', 'adm/tabs', 'adm/tabsboot',
                          'bin', 'etc', 'tmp', 'tmp/trace', 'vcs']:
                params.append(('root', '-', '755', 'dir', '/scsx/bs5800/' + sub, '-'))
              params += [('root', '-', '755', 'dir', X + '/SDS/XNSfileServers', xnsroot),
                       ('root', '-', '755', 'dir', '/XNSfileServers', xnsroot),
                       ('root', '-', '7755', 'dir', '/scsx/bs5800/FS', '-'),
                       ('root', '-', '755', 'dir', scsxxns + '/xns', '-'),
                       ('root', 'staff', '775', 'tstamp', '/scsx/bs5800/.FSstamp', '-')]

        for uid, gid, perm, typ, comp, actual in params:
            if typ == 'ignore':
                continue
            if typ == 'lnk':
                if not os.path.lexists(self.r(comp)):
                    self.symlink(actual, comp)
                continue
            if typ == 'tstamp':
                if mode != 'upgrade':
                    out = self.run_sparc_tool('test.o', os.path.join(self.xist, 'test.o'))
                    os.makedirs(os.path.dirname(self.H(comp)), exist_ok=True)
                    with open(self.H(comp), 'w') as f:
                        f.write(out)
                    self.log(f'  tstamp {comp} = {out.strip()}')
                continue
            if actual == '-':
                actual = comp
            if not self.exists(actual):
                self.mkdir_p(actual)
                self.log(f'  install -d {actual}')
            self.chown(actual, uid, gid)
            if perm != '-':
                self.chmod(actual, perm)
            if self.resolve(comp) == self.resolve(actual):
                continue
            if not os.path.lexists(self.r(comp)):
                self.symlink(actual, comp)
        if not os.path.exists(self.r('/opt')):
            os.makedirs(self.r('/opt'))
        if not os.path.lexists(self.r('/opt/XSoft')):
            self.symlink(xsofttop, '/opt/XSoft')

    # gvconfig.common ---------------------------------------------------------
    def gvconfig(self):
        top = self.read_cfg('toplevel')
        gvdir = os.path.dirname(top)
        self.log('  gvconfig.common')
        os.makedirs(self.r(gvdir + '/logs'), exist_ok=True)
        os.chmod(self.r(gvdir + '/logs'), 0o777)
        self.addids()
        tz = self.read_cfg('timezone')
        self.mkdir_p(top + '/misc')
        with open(self.H(top + '/misc/localTimeZone'), 'w') as f:
            f.write(tz + '\n')
        self.chown(top + '/misc/localTimeZone', 'xwssysu', 'xwssysg')
        self.chmod(top + '/misc/localTimeZone', '775')
        self.log(f'  timezone.common: localTimeZone={tz}')

    def addids(self):
        os.makedirs(self.r('/etc'), exist_ok=True)
        pw, gr = self.r('/etc/passwd'), self.r('/etc/group')
        if not os.path.exists(pw):
            open(pw, 'w').write('root:x:0:1:Super-User:/:/sbin/sh\nbin:x:2:2::/usr/bin:\n'
                                'sys:x:3:3::/:\n')
        if not os.path.exists(gr):
            open(gr, 'w').write('root::0:root\nother::1:\nbin::2:root,bin,daemon\n'
                                'sys::3:root,bin,sys,adm\nstaff::10:\n')
        if not re.search(r'^xwssysg:', open(gr).read(), re.M):
            open(gr, 'a').write('xwssysg::26784:xwssysu\n')
            self.log('  addids.solaris: groupadd -g 26784 xwssysg')
        if not re.search(r'^xwssysu:', open(pw).read(), re.M):
            open(pw, 'a').write('xwssysu:x:26784:1:GVX_User:/home/xwssysu:/bin/csh\n')
            self.log('  addids.solaris: useradd -u 26784 -c GVX_User -s /bin/csh -G xwssysg xwssysu')

    # pre/post scripts --------------------------------------------------------
    def run_script(self, script, package):
        name = os.path.basename(script)
        self.log(f'    script {script}')
        if name == 'install_bwsdata.csh':
            dest = '/XSoft/GVX/system/bwsdata'
            self.cp_rp_contents(os.path.join(self.installdir, 'bwsdata'), dest)
            self.tree_chown_chmod(dest, 'xwssysu', 'xwssysg', '0775')
            # the 2.2+ script also removes StandardSNI.Icons
            if 'StandardSNI' in open(os.path.join(self.xist, script.replace('../XIST/', ''))
                                     if os.path.exists(os.path.join(self.xist, script.replace('../XIST/', ''))) else
                                     os.devnull).read() and self.exists(dest + '/StandardSNI.Icons'):
                os.unlink(self.H(dest + '/StandardSNI.Icons'))
            font = (self.read_cfg('fontsize') or '12')[:2]
            if font == '14':
                os.replace(self.H(dest + '/VPXeroxModern14.novaFont'), self.H(dest) + '/System.NovaFont')
            elif self.exists(dest + '/VPXeroxModern14.novaFont'):
                os.unlink(self.H(dest + '/VPXeroxModern14.novaFont'))
        elif name == 'install_messages.csh':
            dest = '/XSoft/GVX/system/messages'
            self.cp_rp_contents(os.path.join(self.installdir, 'messages'), dest)
            self.tree_chown_chmod(dest, 'xwssysu', 'xwssysg', '0775')
        elif name == 'pre_install_messages.csh':
            dest = self.H('/XSoft/GVX/system/messages')
            for f in os.listdir(os.path.join(self.installdir, 'messages')):
                first = f.split('.')[0]
                for old in glob.glob(os.path.join(glob.escape(dest), glob.escape(first) + '.*')):
                    os.unlink(old)
                    self.log(f'      rm old message file {os.path.basename(old)}')
        elif name == 'install_msfilters.csh':
            dest = '/XSoft/GVX/msfilters'
            self.cp_rp_contents(os.path.join(self.installdir, 'msfilters'), dest)
            self.tree_chown_chmod(dest, 'xwssysu', 'xwssysg', '775')
        elif name == 'lnstartgvx':
            if not os.path.lexists(self.r('/opt/XSoft/bin/startgvx')):
                self.symlink('/opt/XSoft/GVX/bin/startgvx', '/opt/XSoft/bin/startgvx')
        elif name == 'rngvx':
            minor = self.uname_r.split('.')[1]
            if minor == '6':
                os.replace(self.H('/opt/XSoft/GVX/bin/gvx2.6'), self.H('/opt/XSoft/GVX/bin') + '/gvx')
            elif self.exists('/opt/XSoft/GVX/bin/gvx2.6'):
                os.unlink(self.H('/opt/XSoft/GVX/bin/gvx2.6'))
        elif name in ('gvfilelist-pre',):
            d = self.H('/XSoft/GVX/system/bin')
            p = os.path.join(d, 'gvfilelist')
            if not os.path.exists(p):
                open(p, 'w').close()
            os.replace(p, p + '.old')
        elif name in ('gvfilelist-post',):
            d = self.H('/XSoft/GVX/system/bin')
            p = os.path.join(d, 'gvfilelist')
            rt, pt = self.media_ctrl('Release Type'), self.media_ctrl('Partial Type')
            if rt == 'Partial' and pt in ('Base', 'Both'):
                os.replace(p, p + '.new')
                files = {}
                for src in (p + '.old', p + '.new'):
                    for line in open(src):
                        k, _, v = line.rstrip('\n').partition(':')
                        files[k] = v
                with open(p, 'w') as f:
                    for k, v in files.items():
                        f.write(f'{k}:{v}\n')
                os.unlink(p + '.new')
            os.unlink(p + '.old')
        elif name == 'installComm.csh':
            # add_drv of the XNS STREAMS drivers: record what the real system would get
            with open(self.r('/etc/name_to_major'), 'a') as f:
                for i in ['courmux', 'nulls', 'pexti', 'pextim_xpe', 'spcp_tcp', 'xecho_xr', 'xpe_xr', 'xr', 'xs_xr']:
                    f.write(f'{i} {200 + hash(i) % 50}\n')
            with open(self.r('/etc/devlink.tab'), 'a') as f:
                for m, n in [('xecho_xr', 'xecho'), ('xpe_xr', 'xpe'), ('xs_xr', 'xs'), ('pextim_xpe', 'pextim')]:
                    f.write(f'type=ddi_pseudo;name=clone;minor={m}\t{n}\n')
            self.log('      add_drv XNS STREAMS drivers (recorded in /etc/name_to_major, devlink.tab)')
        elif name == 'sharedmem':
            sysf = self.r('/etc/system')
            txt = open(sysf).read() if os.path.exists(sysf) else ''
            if 'shmsys:shminfo_shmmax=0x4000000' not in txt:
                if txt:
                    shutil.copy2(sysf, sysf + '.orig')
                with open(sysf, 'a') as f:
                    f.write(' set shmsys:shminfo_shmmax=0x4000000 \n set shmsys:shminfo_shmmni=200 \n'
                            ' set shmsys:shminfo_shmseg=200 \n forceload: sys/shmsys \n')
            s90 = self.r('/etc/rc3.d/S90xns')
            if os.path.exists(s90):
                body = open(s90).read().replace('/XSoft/Comm', '/opt/XSoft/Comm').replace('/XSoft/GVX', '/opt/XSoft/GVX')
                os.makedirs(self.r('/etc/init.d'), exist_ok=True)
                os.makedirs(self.r('/etc/rc2.d'), exist_ok=True)
                open(self.r('/etc/init.d/xns'), 'w').write(body)
                os.chmod(self.r('/etc/init.d/xns'), 0o775)
                for l in ('/etc/rc3.d/S90xns', '/etc/rc2.d/K90xns'):
                    if os.path.lexists(self.r(l)):
                        os.unlink(self.r(l))
                    os.link(self.r('/etc/init.d/xns'), self.r(l))
        elif name == 'xnsupsetup.csh':
            # generate xnsup from xnsup.awk (domain/org from config.dat); no XNS ethernet ifaces
            awkp = self.H('/XSoft/Comm/bin/xnsup.awk')
            body = open(awkp).read().replace('/XSoft/Comm', '/opt/XSoft/Comm')
            open(awkp, 'w').write(body); os.chmod(awkp, 0o755)
            tmpin = os.path.join(self.tmp, 'xnsup.tmp')
            open(tmpin, 'w').write('\n' + (self.read_cfg('domain') or ' ') + '\n' + (self.read_cfg('organ') or ' ') + '\n')
            res = subprocess.run(['awk', '-f', awkp, tmpin], capture_output=True, text=True)
            open(self.H('/XSoft/Comm/bin') + '/xnsup', 'w').write(res.stdout)
            os.chmod(self.H('/XSoft/Comm/bin/xnsup'), 0o755)
            os.unlink(tmpin)
            for f, old, new in [('/XSoft/Comm/bin/xnssetup.csh', '/XSoft/Comm', '/opt/XSoft/Comm'),
                                ('/XSoft/GVX/misc/timezoneinput.csh', '/XSoft/GVX', '/opt/XSoft/GVX')]:
                if self.exists(f):
                    hp = self.H(f)
                    body = open(hp, encoding='latin1').read().replace(old, new, 1)
                    open(hp, 'w', encoding='latin1').write(body); os.chmod(hp, 0o755)
        elif name in ('install_gvxonlinehelp.csh', 'install_sdsnal.csh'):
            src = 'GVXOnlineHelp' if 'gvx' in name else 'SDSNAL'
            dest = '/online' if 'gvx' in name else '/nal'
            if not self.exists(dest):
                raise SystemExit(f"Can't find directory '{dest}'")
            self.cp_rp_contents(os.path.join(self.installdir, src), dest)
            for dp, dns, fns in os.walk(self.H(dest)):
                for n in dns + fns:
                    try:
                        os.chown(os.path.join(dp, n), UIDS['xwssysu'], GIDS['xwssysg'], follow_symlinks=False)
                    except PermissionError:
                        pass   # an install by an ordinary user keeps the user's ownership
            x11 = '/usr/lib/X11'
            os.makedirs(self.r(x11 + '/app-defaults'), exist_ok=True)
            krsm = self.r(x11 + '/app-defaults/KRSM')
            if os.path.lexists(krsm):
                os.unlink(krsm)
            self.symlink(dest + '/data/KRSM', x11 + '/app-defaults/KRSM')
            sym = os.path.join(self.installdir, src, 'bin/sun_bind.sym')
            kdb = self.r(x11 + '/XKeysymDB')
            have = open(kdb, encoding='latin1').read() if os.path.exists(kdb) else ''
            binds = [l.split(':')[0] for l in open(sym, encoding='latin1') if l.strip()]
            if not all(b in have for b in binds):
                with open(kdb, 'a', encoding='latin1') as f:
                    f.write(open(sym, encoding='latin1').read())
                self.log(f'      osf bindings appended to {x11}/XKeysymDB')
        elif name == 'cdeinstall':
            n = 0
            for dp, dns, fns in os.walk(self.r('/usr/dt/app-defaults')):
                for fn in fns:
                    if fn == 'Dtwm':
                        f = os.path.join(dp, fn)
                        if 'startupKeyFocus:\tFalse' not in open(f, encoding='latin1').read():
                            open(f, 'a').write('Dtwm*startupKeyFocus:\tFalse\n')
                            n += 1
            self.log(f'      cdeinstall: {n} CDE Dtwm resource files updated')
        elif name in ('cpnamefs', 'fslogin-post', 'scsxpost', 'cpcatprints'):
            src = os.path.join(self.installdir, package, name)
            self.log(f'      SDS file-service post script {name}:')
            for line in open(src, encoding='latin1'):
                if line.strip() and not line.startswith('#'):
                    self.log('        | ' + line.rstrip())
            self.sds_post(name)
        else:
            raise SystemExit(f'unhandled installer script {script}')

    def set_sds_resources(self):
        """dsscripts/setSDSResources.csh: give PCR more I/O processes and threads when this
        workstation hosts GVDS services, by wrapping the gvx initiator in a shell script."""
        self.log('  dsscripts/setSDSResources.csh')
        dat = open(os.path.join(self.tmp, 'install.dat')).read().splitlines()
        inst = '/opt/XSoft/SDS/system/installSDS.dat'
        if self.exists(inst):
            svc = sum(1 for l in open(self.H(inst)) if re.search('tag-GVDS_(Clearinghouse|Mail|Print)_Service', l) and 'with' not in l)
        else:
            svc = sum(1 for l in dat if 'GVDS' in l and 'Time' not in l and 'Service' in l)
        gvx = '/opt/XSoft/GVX/bin/gvx'
        if not self.exists(gvx):
            self.log('    gvx not installed: PCR resources not increased')
            return
        threads = 105 if svc == 1 else 130
        body = open(self.H(gvx), 'rb').read()
        if body[:4] == b'\x7fELF':
            shutil.copy2(self.H(gvx), self.H('/opt/XSoft/GVX/bin') + '/gvx.initiator')
            with open(self.H(gvx), 'w') as f:
                f.write('#! /bin/sh\n')
                f.write(f'XWS_PCRARGS="-striop 5 -thread {threads}"\n')
                f.write('export XWS_PCRARGS\n')
                f.write('exec /opt/XSoft/GVX/bin/gvx.initiator $*\n')
            os.chmod(self.H(gvx), 0o755)
            self.log(f'    {svc} GVDS services: gvx -> wrapper (XWS_PCRARGS="-striop 5 -thread {threads}"), '
                     f'binary kept as gvx.initiator')
        else:
            txt = body.decode('latin1')
            txt = re.sub(r'^XWS_PCRARGS=.*$', f'XWS_PCRARGS="-striop 5 -thread {threads}"', txt, flags=re.M)
            open(self.H(gvx), 'w', encoding='latin1').write(txt)
            self.log(f'    gvx wrapper already present: XWS_PCRARGS set to -striop 5 -thread {threads}')

    def sds_post(self, name):
        if name == 'cpnamefs':
            shutil.copy2(self.H('/scsx/bs5800/FS/NAME.FS'), self.H('/scsx/bs5800/FS') + '/NAME.FS.save')
        elif name == 'fslogin-post':
            # xnsadm's .login: the default domain and organization, then the 58adm TTY
            dom = self.read_cfg('domain') or 'Home'; org = self.read_cfg('organ') or 'Xerox'
            lg = self.H('/scsx/bs5800/.login')
            old = open(lg, encoding='latin1').read() if os.path.exists(lg) else ''
            if old:
                shutil.copy2(lg, lg + '.last')
            keep = [l for l in old.splitlines() if not re.match(r'\s*(setenv\s*BS5800_DEF_(DOM|ORG)|bin/58adm|logout)', l)]
            keep += [f'setenv BS5800_DEF_ORG "{org}"', f'setenv BS5800_DEF_DOM "{dom}"', 'bin/58adm', 'logout']
            open(lg, 'w', encoding='latin1').write('\n'.join(keep) + '\n')
            self.log(f'        xnsadm .login: domain {dom}, organization {org}, then bin/58adm')
        elif name == 'scsxpost':
            # the SunOS System V utilities it checks for are provided at activation
            # (/usr/5bin); fixval (the permission list) and 58boot run once the programs
            # are translated (tools/gvx-services.sh)
            # (relative links: they stay inside a relocatable install)
            for link, target in (('/etc/XNSusers', '../opt/XSoft/SDS/system/XNSusers'),
                                 ('/etc/xnsfs/config', '../../opt/XSoft/SDS/system/config')):
                if not os.path.lexists(self.r(link)):
                    os.makedirs(os.path.dirname(self.r(link)), exist_ok=True)
                    os.symlink(target, self.r(link))
                    self.log(f'        ln -s {target} {link}')
        # (cpcatprints and the rest only touch the live system: rc, crontab)

    # installdriver -------------------------------------------------------------
    def installdriver(self, itype):
        lst = [l.split() for l in open(os.path.join(self.tmp, 'install.list'))]
        self.createdir(itype, self.family)
        n = 0
        for items in lst:
            if len(items) < 12:
                break
            fam, package, tag, where, applname, access, owner, group, pre, post, check, size = items[:12]
            if applname == 'BLANK':
                continue
            if pre != 'BLANK':
                self.run_script(pre, package)
            src = os.path.join(self.installdir, package, applname)
            if not os.path.exists(src):
                raise SystemExit(f'installdriver: source missing {src}')
            self.mkdir_p(where)
            self.cp_p(src, where)
            fp = where + '/' + applname
            self.chown(fp, owner, group)
            self.chmod(fp, access)
            n += 1
            self.log(f'  [{package}] {tag}: {applname} -> {where} ({access} {owner}:{group}, {size} KB)')
            if post != 'BLANK':
                self.run_script(post, package)
        if 'tag-Link_To_Mastersoft_Word' in open(os.path.join(self.tmp, 'install.list')).read():
            if os.path.lexists(self.r('/wfw')):
                os.unlink(self.r('/wfw'))
            self.symlink('/opt/XSoft/GVX/msfilters', '/wfw')
        self.log(f'  installdriver: {n} files installed for family {self.family}')

    def copylicensefile(self, src):
        d = '/XSoft/License'
        if not self.exists(d):
            self.createdir('install', 'LicenseServer')
        dst = self.H(d) + '/license.dat'
        if os.path.exists(dst):
            if open(dst, 'rb').read() == open(src, 'rb').read():
                return
            os.replace(dst, dst + '.old')
        shutil.copy2(src, dst)
        self.chown(d + '/license.dat', 'root', 'staff')
        self.chmod(d + '/license.dat', '755')
        self.log(f'  copylicensefile.csh {src} -> {d}/license.dat')

    # IPinstall.csh ------------------------------------------------------------
    def ipinstall(self, itype, selections, license_path=None):
        fam = self.family
        for s in selections:
            self.add_install_dat(s)
        if fam == 'GVX':
            if itype == 'install':
                for t in ('tag-Registration_Tool', 'tag-Disk_Space_Warning', 'tag-Document_Common_Software'):
                    self.add_install_dat('module *' + t)
                dat = open(os.path.join(self.tmp, 'install.dat')).read()
                for t in ('tag-Document_Viewer', 'tag-Window_to_UNIX_File_System'):
                    if t not in dat:
                        self.add_install_dat('module *' + t)
                if 'xns:yesCell' in open(os.path.join(self.tmp, 'config.dat')).read():
                    for t in ('tag-GVX_Network_Access', 'tag-Reference_Icons'):
                        if t not in dat:
                            self.add_install_dat('module *' + t)
                self.expand_and_lookup()     # first pass computes /tmp/totalsize
                self.gvconfig()
                for p in ('bwsdata', 'messages', 'etcxns', 'sharedxws', 'gvxbase', 'usrxns'):
                    self.add_install_dat('package ' + p)
            else:
                rt = self.media_ctrl('Release Type'); pt = self.media_ctrl('Partial Type')
                if rt == 'Partial' and pt in ('Both', 'Base'):
                    minor = self.uname_r.split('.')[1]
                    ex = {'5': 'etcxnsS25', '6': 'etcxnsS26'}.get(minor, 'etcxns')
                    self.add_install_dat('package ' + ex)
                    self.add_install_dat('module *tag-Registration_Tool')
                    self.add_install_dat('package bwsdata')
                    self.add_install_dat('package messages')
                    self.add_install_dat('package ' + ('sharedxwsS26' if minor == '6' else 'sharedxws'))
                    self.add_install_dat('package gvxbase')
                    sv = open(self.H('/opt/XSoft/GVX/system/bin/systemversion')).read()
                    self.langline = [l for l in sv.splitlines() if 'language' in l]
                    minorv = re.search(r'Release Minor Version:\s*(\S+)', sv).group(1)
                    self.log(f'  upgrading from installed minor version {minorv}')
                    if minorv != '2':
                        self.add_install_dat('package gvxbase')
                        self.add_install_dat('package usrxns')
        elif fam == 'SDS':
            cfg = self.read_cfg('config') or ''
            if 'gvdsCell' in cfg:
                self.set_sds_resources()
                for p in ('etcxns', 'sdsbase', 'usrxns'):
                    self.add_install_dat('package ' + p)
            if 'fsCell' in cfg:
                for p in ('etcxns', 'usrxns', 'scsx', 'fileservice', 'gapbase'):
                    self.add_install_dat('package ' + p)
                for tag in ('tag-fsconfig', 'tag-fsXNSusers'):
                    for line in open(os.path.join(self.cf, 'moduleparams')):
                        f = line.split()
                        if len(f) > 4 and f[2] == tag and not self.exists(f[3] + '/' + f[4]):
                            self.add_install_dat('package ' + f[1])
        elif fam == 'LicenseServer':
            self.add_install_dat('package LicenseServer')
        elif fam == 'OnlineHelp':
            # IPinstall.csh: the packages of the cells chosen (SDSNAL: the Shared Document
            # Services help, only with SDS)
            cells = (self.read_cfg('config') or 'gvxCell').split()
            olds = []
            if 'gvxCell' in cells or 'sdsCell' not in cells:
                self.add_install_dat('package GVXOnlineHelp'); olds.append('/online')
            if 'sdsCell' in cells:
                self.add_install_dat('package SDSNAL'); olds.append('/nal')
            # preinstall_gvxonlinehelp.csh / preinstall_sdsnal.csh: remove old help trees
            for old in olds:
                if os.path.lexists(self.r(old)):
                    if os.path.islink(self.r(old)):
                        tgt = self.resolve(old)
                        shutil.rmtree(self.r(tgt), ignore_errors=True)
                        os.unlink(self.r(old))
                    else:
                        shutil.rmtree(self.r(old), ignore_errors=True)
                    self.log(f'  preinstall: removed old {old}')

        self.expand_and_lookup()
        self.installdriver(itype if fam == 'GVX' else 'install')

        lic = self.read_cfg('lsdatdir')
        if lic:
            self.copylicensefile(lic)
        elif not self.exists('/XSoft/License/license.dat') and os.path.exists(
                os.path.join(self.installdir, 'LicenseServer/license.templ')):
            self.copylicensefile(os.path.join(self.installdir, 'LicenseServer/license.templ'))

        if fam == 'GVX':
            dat = open(os.path.join(self.tmp, 'install.dat')).read()
            if re.search(r'tag-(Extended_Language_Option|GVX_Chinese_Text_Capability|GVX_Japanese_Text_Capability|'
                         r'GVX_Chinese_Classic_Fonts|VP_Chinese_Modern_Fonts|VP_Japanese_Classic_Fonts)\b', dat):
                bd = self.H('/XSoft/GVX/system/bwsdata')
                if os.path.exists(os.path.join(bd, 'USELWorkstationProfile')):
                    if os.path.exists(os.path.join(bd, 'WorkstationProfile')):
                        os.replace(os.path.join(bd, 'WorkstationProfile'), os.path.join(bd, 'WorkstationProfile.old'))
                    shutil.copy2(os.path.join(bd, 'USELWorkstationProfile'), os.path.join(bd, 'WorkstationProfile'))
                    self.chown('/XSoft/GVX/system/bwsdata/WorkstationProfile', 'xwssysu', 'xwssysg')
                    self.log('  Pacific Rim option selected: WorkstationProfile <- USELWorkstationProfile')
            svp = self.H('/opt/XSoft/GVX/system/bin/systemversion')
            if itype == 'install':
                lang = self.read_cfg('language')
                text = self.media_ctrl(lang)
                with open(svp, 'a') as f:
                    f.write(f'{lang}:\t {text}\n')
                if 'xns:yesCell' not in open(os.path.join(self.tmp, 'config.dat')).read():
                    p = self.H('/XSoft/GVX/system/bwsdata/DefaultStartupSW.data')
                    sw = open(p).read().strip() + 'U'
                    os.replace(p, p + '.old')
                    open(p, 'w').write(sw + '\n')
                    self.chown('/XSoft/GVX/system/bwsdata/DefaultStartupSW.data', 'xwssysu', 'xwssysg')
                    os.chmod(p, 0o775)
                    self.log(f'  standalone configuration: DefaultStartupSW.data = {sw}')
            else:
                sv = open(svp).read()
                for l in getattr(self, 'langline', []):
                    if l.split(':')[0] not in sv:
                        open(svp, 'a').write(l + '\n')
        self.log(f'== XIST {itype} of family {fam} complete')


# Mutually exclusive choices in the XIST GUI: a workstation (and a GVDS print
# server) drives exactly one local printer engine.  We keep the HP LaserJet III
# (PCL5) engine because its output can be fed to any modern PCL/CUPS printer and is what
# the virtual printer (tools/gvx-printd.py) renders to PDF.  --printer picks another engine
# of the PCL family (4213_Laser_Jet_IIID, HP_Laser_Jet_IIISi, ...); SparcPrinter (/dev/lpvi),
# XES_Printer and Newsprinter_20 speak other protocols the virtual printer does not render.
CHOSEN_PRINTER = 'HP_Laser_Jet_III'
PCL_PRINTERS = ('HP_Laser_Jet_III', '4213_Laser_Jet_IIID', 'HP_Laser_Jet_IIISi',
                'HP_Laser_Jet_IIISi_LEF', 'HP_Laser_Jet_IIISi_Long')
PRINTER_CHOICE = re.compile(r'^\*tag-(Local_Printing_with|GVDS_Print_Service_with)_(.*)$')


def menu_selection(menu_path, log=print):
    """Custom install with every optional package/module on the menu checked."""
    sel = []
    for line in open(menu_path, encoding='latin1'):
        f = line.strip().split('|')
        if len(f) > 3 and f[1] == '3':
            sel.append('package ' + f[2])
        elif len(f) > 3 and f[1] == '4':
            m = PRINTER_CHOICE.match(f[2])
            if m and m.group(2) != CHOSEN_PRINTER:
                log(f'   (exclusive choice) not selecting {f[2]}')
                continue
            sel.append('module ' + f[2])
    return sel


def allow_owner_writes():
    """An installation by an ordinary user: the CD's files arrive read-only (0444/0555, as
    root installed them), and the installer goes on to edit some of them, which root may do
    regardless.  Give a file (and its directory) the owner's write permission when a write
    open is refused."""
    import builtins
    real_open = builtins.open

    def writable(path):
        for q in (path, os.path.dirname(os.path.abspath(path))):
            try:
                os.chmod(q, os.stat(q).st_mode | 0o200)
            except OSError:
                pass

    def open_w(file, mode='r', *a, **k):
        try:
            return real_open(file, mode, *a, **k)
        except PermissionError:
            if isinstance(file, (str, bytes, os.PathLike)) and any(c in mode for c in 'wax+'):
                writable(os.fsdecode(file))
                return real_open(file, mode, *a, **k)
            raise
    builtins.open = open_w


def main():
    if os.geteuid() != 0:
        allow_owner_writes()
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True)
    ap.add_argument('--cd21', required=True, help='GVX 2.1 installdir.Solaris')
    ap.add_argument('--cd233', required=True, help='GVX 2.3.3 English/installdir.Solaris')
    ap.add_argument('--cd232', help='GVX 2.3.2 English/installdir.Solaris (fills truncated 2.3.3 files)')
    ap.add_argument('--license', required=True)
    ap.add_argument('--sparc-tools', required=True, help='dir with translated XIST helper binaries')
    ap.add_argument('--uname-r', default='5.6', help='emulated Solaris release (5.6 = Solaris 2.6 path)')
    ap.add_argument('--stage', choices=['all', '21', '233'], default='all')
    ap.add_argument('--no-sds', action='store_true',
                    help='skip Shared Document Services (the SDS family: GVDS Clearinghouse, mail, print and '
                         'file services, and its NAL help) - a plain GVX workstation')
    ap.add_argument('--standalone', action='store_true',
                    help='XNS: no (standalone workstation, boot switch U); same as GVX_STANDALONE=yes')
    ap.add_argument('--printer', default=os.environ.get('GVX_PRINTER_MODEL', 'HP_Laser_Jet_III'),
                    help='Local Printing engine (default HP_Laser_Jet_III; PCL family: ' + ', '.join(PCL_PRINTERS) +
                         '; also SparcPrinter, XES_Printer, Newsprinter_20, which the virtual printer cannot render)')
    a = ap.parse_args()
    globals()['CHOSEN_PRINTER'] = a.printer
    if a.printer not in PCL_PRINTERS:
        print(f'warning: {a.printer} is not a PCL engine; the virtual printer will not render its jobs')

    os.makedirs(a.root, exist_ok=True)
    os.makedirs(os.path.join(a.root, 'opt'), exist_ok=True)
    logp = os.path.join(a.root, 'mockinstall.log')
    log = open(logp, 'a')
    ins = Installer(a.root, a.sparc_tools, a.uname_r, log)
    lic = os.path.abspath(a.license)

    if a.standalone:
        os.environ['GVX_STANDALONE'] = 'yes'
    gvx_cfg = ['toplevel:/opt/XSoft/GVX', 'appls:/opt/XSoft/GVX/newAppls',
               'desktops:/opt/XSoft/GVX/desktops', 'bin:/opt/XSoft/GVX/system/bin',
               'xnsloc:/opt/XSoft/Comm', 'language:language1', 'timezone:PacificStd',
               'fontsize:12Cell', 'xns:' + ('noCell' if os.environ.get('GVX_STANDALONE') == 'yes' else 'yesCell'), 'domain:' + os.environ.get('GVX_XNS_DOMAIN', 'Home'),
               'organ:' + os.environ.get('GVX_XNS_ORG', 'Xerox'), 'lsdatdir:' + lic]

    if a.stage in ('all', '21'):
        # the Xerox Type 1 printer fonts of the 2.1 CD (PostScriptPrinterFonts, beside
        # installdir.Solaris), which tools/gvx-lp.py embeds in UNIX Printing jobs
        psf = os.path.join(os.path.dirname(os.path.abspath(a.cd21)), 'PostScriptPrinterFonts')
        if os.path.isdir(psf):
            dst = os.path.join(a.root, 'opt/XSoft/GVX/psfonts')
            os.makedirs(dst, exist_ok=True)
            for f in glob.glob(os.path.join(psf, '*')):
                if f.lower().endswith(('.pfb', '.pfa', '.afm')):
                    shutil.copy2(f, os.path.join(dst, os.path.basename(f).lower()))
            ins.log(f'== PostScript printer fonts copied to /opt/XSoft/GVX/psfonts')
        ins.log('######## GVX 2.1 (media 2.1j) full installation ########')
        # family GVX: every package and module offered by GVX.menu (Custom install, all checked)
        ins.begin_session(a.cd21, 'GVX', gvx_cfg)
        open(os.path.join(ins.tmp, 'installtype'), 'w').write('setenv INSTALLTYPE install\n')
        ins.ipinstall('install', menu_selection(os.path.join(a.cd21, 'controlfiles/GVX.menu'), ins.log))
        # family LicenseServer
        ins.begin_session(a.cd21, 'LicenseServer', ['toplevel:/opt/XSoft/License', 'lsdatdir:' + lic])
        ins.ipinstall('install', [])
        # family OnlineHelp (GVX + SDS NAL)
        ins.begin_session(a.cd21, 'OnlineHelp', ['config:gvxCell' + ('' if a.no_sds else ' sdsCell'),
                                                 'gvxEntry:/opt/XSoft/online', 'sdsEntry:/opt/XSoft/nal'])
        ins.ipinstall('install', [])
        # family SDS: GVDS document services hosted in GVX, and the XNS File Service (fsCell:
        # the Siemens BS5800 Courier server in /scsx, run as Unix processes).  Its scsxpost
        # script wants the SunOS System V utilities (/usr/5bin): the install provides them.
        if a.no_sds:
            ins.log('== SDS (Shared Document Services) skipped (--no-sds)')
        else:
            ins.begin_session(a.cd21, 'SDS', ['config:gvdsCell fsCell', 'sdsloc:/opt/XSoft/SDS',
                                              'scsxroot:/opt/XSoft/SDS/scsx', 'fsvol:/opt/XSoft/SDS/XNSfileServers'])
            ins.ipinstall('install', menu_selection(os.path.join(a.cd21, 'controlfiles/SDS.menu'), ins.log))

    if a.stage in ('all', '233'):
        ins.log('######## GVX 2.3.3 upgrade (media 2.3, CD 19990422) ########')
        cd233 = a.cd233
        if a.cd232:
            # the 2.3.3 image is truncated; overlay the byte-identical 2.3.2 XIST pieces
            overlay = os.path.join(a.root, '..', 'gvx233-installdir')
            overlay = os.path.abspath(overlay)
            if not os.path.exists(overlay):
                shutil.copytree(a.cd233, overlay, symlinks=True)
                for dp, dns, fns in os.walk(a.cd232):
                    for fn in fns:
                        s = os.path.join(dp, fn)
                        rel = os.path.relpath(s, a.cd232)
                        d = os.path.join(overlay, rel)
                        if not os.path.exists(d):
                            os.makedirs(os.path.dirname(d), exist_ok=True)
                            shutil.copy2(s, d)
                            ins.log(f'  restored truncated 2.3.3 file from 2.3.2: {rel}')
            cd233 = overlay
        cfg = gvx_cfg[:]
        ins.begin_session(cd233, 'GVX', cfg)
        open(os.path.join(ins.tmp, 'installtype'), 'w').write('setenv INSTALLTYPE upgrade\n')
        open(os.path.join(ins.tmp, 'tmpconfig.dat'), 'w').write('')
        ins.ipinstall('upgrade', menu_selection(os.path.join(cd233, 'controlfiles/GVX.menu'), ins.log))
        if not a.no_sds:
            ins.begin_session(cd233, 'SDS', ['config:gvdsCell fsCell', 'sdsloc:/opt/XSoft/SDS',
                                             'scsxroot:/opt/XSoft/SDS/scsx', 'fsvol:/opt/XSoft/SDS/XNSfileServers'])
            ins.ipinstall('install', menu_selection(os.path.join(cd233, 'controlfiles/SDS.menu'), ins.log))
        # The GVX upgrade installs the Solaris 2.6 build of the XNS STREAMS drivers
        # (etcxnsS26); the SDS install then puts the generic 2.3.3 build (etcxns) over them,
        # which is what the XNS host (xnskernel) runs: the 2.6 courmux needs kernel services
        # it does not emulate (GlobalView's BWS listener fails at boot).  Without SDS, put
        # the generic drivers and tihelper in place the same way.
        gen = os.path.join(cd233, 'etcxns')
        for f in ('courmux', 'nulls', 'pexti', 'pextim_xpe', 'spcp_tcp', 'xecho_xr', 'xpe_xr', 'xr', 'xs_xr', 'tihelper'):
            src = os.path.join(gen, f)
            dst = ins.H('/opt/XSoft/Comm/bin/' + f) if f == 'tihelper' else ins.H('/kernel/drv/' + f)
            if os.path.isfile(src) and os.path.exists(dst):
                shutil.copy2(src, dst)
        ins.log('== XNS STREAMS drivers and tihelper: the generic 2.3.3 build (etcxns)')
    ins.log('mock installation finished')


if __name__ == '__main__':
    main()
