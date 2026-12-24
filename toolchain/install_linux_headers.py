#!/usr/bin/env python3
# FILE: toolchain/install_linux_headers.py
# Install the user-space API headers of a Linux source tree for one architecture, as "make headers_install"
# does, without the kernel's build system: copy include/uapi and the architecture's headers,
# strip kernel-only annotations, and generate the asm wrappers and linux/version.h.
#
# Usage: install_linux_headers.py LINUX_SRC OUT_INCLUDE_DIR VERSION [ARCH]
# ARCH is the kernel's name for it: riscv (the default) or arm64.

import os
import re
import shutil
import sys

src, out, version = sys.argv[1], sys.argv[2], sys.argv[3]
arch = sys.argv[4] if len(sys.argv) > 4 else 'riscv'
# The system call ABIs of arch/<arch>/kernel/Makefile.syscalls (syscall_abis_64)
ABIS = {'riscv': {'riscv', 'rlimit', 'memfd_secret'}, 'arm64': {'renameat', 'rlimit', 'memfd_secret'}}

SUBST = [
    (re.compile(r'([\s(])(__user|__force|__iomem)\s'), r'\1'),
    (re.compile(r'__attribute_const__(\s|$)', re.M), r'\1'),
    (re.compile(r'^#include <linux/compiler(|_types)\.h>', re.M), ''),
    (re.compile(r'(^|[^a-zA-Z0-9])__packed([^a-zA-Z0-9_]|$)', re.M), r'\1__attribute__((packed))\2'),
    (re.compile(r'(^|[\s(])(inline|asm|volatile)([\s(]|$)', re.M), r'\1__\2__\3'),
    (re.compile(r'#(ifndef|define|endif\s*/[*])\s*_UAPI', re.M), r'#\1 '),
]


def install(path, dest):
    with open(path, encoding='utf-8', errors='surrogateescape') as f:
        text = f.read()
    for pattern, repl in SUBST:
        text = pattern.sub(repl, text)
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    with open(dest, 'w', encoding='utf-8', errors='surrogateescape') as f:
        f.write(text)


def tree(base, dest):
    for root, _, files in os.walk(base):
        for name in files:
            if name.endswith('.h'):
                rel = os.path.relpath(os.path.join(root, name), base)
                install(os.path.join(root, name), os.path.join(dest, rel))


if os.path.isdir(out):
    shutil.rmtree(out)
tree(os.path.join(src, 'include/uapi'), out)
tree(os.path.join(src, 'arch', arch, 'include/uapi'), out)

# Headers every architecture must have; those the architecture does not provide come from
# asm-generic.
wanted = []
for kbuild in ('include/uapi/asm-generic/Kbuild', 'arch/%s/include/uapi/asm/Kbuild' % arch):
    with open(os.path.join(src, kbuild)) as f:
        wanted += re.findall(r'^(?:mandatory|generic)-y\s*\+=\s*(\S+\.h)', f.read(), re.M)
for name in wanted:
    dest = os.path.join(out, 'asm', name)
    if not os.path.exists(dest):
        with open(dest, 'w') as f:
            f.write('#include <asm-generic/%s>\n' % name)

# System call numbers, generated from the common table for the architecture's 64-bit ABIs
abis = {'common', '64'} | ABIS[arch]
calls = []
with open(os.path.join(src, 'scripts/syscall.tbl')) as f:
    for line in f:
        fields = line.split()
        if len(fields) >= 3 and not fields[0].startswith('#') and fields[1] in abis:
            calls.append((int(fields[0]), fields[2]))
with open(os.path.join(out, 'asm/unistd_64.h'), 'w') as f:
    f.write('#ifndef _ASM_UNISTD_64_H\n#define _ASM_UNISTD_64_H\n\n')
    for nr, name in calls:
        f.write('#define __NR_%s %d\n' % (name, nr))
    f.write('\n#endif\n')

major, minor, patch = (int(x) for x in (version.split('.') + ['0'])[:3])
with open(os.path.join(out, 'linux/version.h'), 'w') as f:
    f.write('#define LINUX_VERSION_CODE %d\n' % ((major << 16) + (minor << 8) + min(patch, 255)))
    f.write('#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))\n')
    f.write('#define LINUX_VERSION_MAJOR %d\n#define LINUX_VERSION_PATCHLEVEL %d\n' % (major, minor))
    f.write('#define LINUX_VERSION_SUBLEVEL %d\n' % patch)
