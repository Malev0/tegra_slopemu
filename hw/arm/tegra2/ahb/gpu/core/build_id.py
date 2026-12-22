#!/usr/bin/env python3
# Writes a header with a hash of the sources that decide what the shader cache
# holds (translator, its environment, renderer), and a depfile for ninja.
#
# This work is licensed under the terms of the GNU GPL, version 2 or later.

import hashlib
import os
import sys


def main():
    header, depfile, root = sys.argv[1:4]
    core = os.path.join(root, 'core')
    paths = [os.path.join(core, name) for name in (
        'draw.h', 'engine.h', 'renderer.h', 'shader.cc', 'shader.h',
        'shader_store.cc', 'shader_store.h', 'gl/renderer.cc', 'build_id.py')]
    directories = []
    for directory, subdirectories, files in os.walk(
            os.path.join(root, 'third_party', 'yuzu', 'src')):
        subdirectories.sort()
        directories.append(directory)
        paths.extend(os.path.join(directory, name) for name in sorted(files))

    digest = hashlib.sha256()
    for path in paths:
        with open(path, 'rb') as f:
            data = f.read().replace(b'\r\n', b'\n')
        name = os.path.relpath(path, root).replace(os.sep, '/')
        digest.update(f'{name}\0{len(data)}\0'.encode())
        digest.update(data)

    text = f'#define T239_SHADER_BUILD_ID "{digest.hexdigest()[:32]}"\n'
    try:
        with open(header) as f:
            unchanged = f.read() == text
    except OSError:
        unchanged = False
    if not unchanged:
        with open(header, 'w') as f:
            f.write(text)

    def escape(path):
        return path.replace(os.sep, '/').replace(' ', '\\ ')

    with open(depfile, 'w') as f:
        f.write(escape(header) + ': ' +
                ' '.join(map(escape, directories + paths)) + '\n')


main()
