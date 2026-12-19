"""Write a .dirlist index into every directory under a folder.

usage: python -I mkdirlist.py <folder>

The emulated FS reaches host folders through ARM semihosting, which cannot list
directories. Ozone's host file system (stratosphere/fs/source/fs_host_file_system.cpp)
reads this index instead. One entry per line:
    D <name>           a directory
    F <size> <name>    a file
"""
import os
import sys

LIST = '.dirlist'


def write_lists(root):
    count = 0
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        lines = [f'D {d}' for d in dirnames]
        for f in sorted(filenames):
            if f == LIST:
                continue
            lines.append(f'F {os.path.getsize(os.path.join(dirpath, f))} {f}')
        data = ('\n'.join(lines) + '\n') if lines else ''
        path = os.path.join(dirpath, LIST)
        old = None
        if os.path.exists(path):
            with open(path, 'r', encoding='utf-8', newline='') as fh:
                old = fh.read()
        if old != data:
            with open(path, 'w', encoding='utf-8', newline='') as fh:
                fh.write(data)
        count += 1
    return count


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    root = sys.argv[1]
    if not os.path.isdir(root):
        sys.exit(f'{root} is not a directory')
    print(f'{write_lists(root)} directories indexed under {root}')


if __name__ == '__main__':
    main()
