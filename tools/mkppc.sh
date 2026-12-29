#!/bin/sh
# Assembles src/ppc_counters.S and writes it as a C array to src/ppc_counters.h.
# Needs powerpc-linux-gnu-gcc (any version) and python3.
set -e
cd "$(dirname "$0")/../src"
T=$(mktemp -d)
powerpc-linux-gnu-gcc -c -mcpu=powerpc -mbig-endian ppc_counters.S -o "$T/ppc.o"
powerpc-linux-gnu-ld -Ttext=0 -e _start --oformat binary "$T/ppc.o" -o "$T/ppc.bin"
python3 - "$T/ppc.bin" <<'P'
import sys
d = open(sys.argv[1], 'rb').read()
w = ['0x%08x' % int.from_bytes(d[i:i + 4], 'big') for i in range(0, len(d), 4)]
o = ['/* Generated from ppc_counters.S by tools/mkppc.sh: do not edit */', '',
     'static const unsigned long ppc_counters[] = {']
o += ['    ' + ', '.join(w[i:i + 6]) + ',' for i in range(0, len(w), 6)]
o += ['};', '']
open('ppc_counters.h', 'w', newline='\n').write('\n'.join(o))
P
rm -r "$T"
