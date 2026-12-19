#!/usr/bin/env python3

from pathlib import PurePath
import errno
import json
import os
import subprocess
import sys

def destdir_join(d1: str, d2: str) -> str:
    if not d1:
        return d2
    # c:\destdir + c:\prefix must produce c:\destdir\prefix
    return str(PurePath(d1, *PurePath(d2).parts[1:]))

introspect = os.environ.get('MESONINTROSPECT')
# On Windows Meson quotes the executable path in MESONINTROSPECT.
# Use the active build environment so spaces and backslashes survive.
command = ([sys.executable, '-m', 'mesonbuild.mesonmain', 'introspect']
           if os.name == 'nt' else introspect.split(' '))
out = subprocess.run([*command, '--installed'],
                     stdout=subprocess.PIPE, check=True).stdout
windows_no_symlinks = False
for source, dest in json.loads(out).items():
    if windows_no_symlinks:
        continue
    bundle_dest = destdir_join('qemu-bundle', dest)
    path = os.path.dirname(bundle_dest)
    try:
        os.makedirs(path, exist_ok=True)
    except BaseException as e:
        print(f'error making directory {path}', file=sys.stderr)
        raise e
    try:
        os.symlink(source, bundle_dest)
    except BaseException as e:
        if not isinstance(e, OSError) or e.errno != errno.EEXIST:
            # Without Developer Mode, Windows refuses symlinks (ERROR_PRIVILEGE_NOT_HELD).
            # The qemu-bundle tree only helps run QEMU from the build folder with its
            # data files, so skip it instead of failing the configure step.
            if os.name == 'nt' and getattr(e, 'winerror', None) == 1314:
                print('warning: no symlink permission (enable Developer Mode); '
                      'skipping the qemu-bundle tree', file=sys.stderr)
                windows_no_symlinks = True
                continue
            if os.name == 'nt':
                print('Please enable Developer Mode to support soft link '
                      'without Administrator permission')
            print(f'error making symbolic link {dest}', file=sys.stderr)
            raise e
