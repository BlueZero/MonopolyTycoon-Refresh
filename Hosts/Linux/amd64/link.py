"""Link the freestanding adapter without a 32-bit CRT, interpreter or libraries."""
import os
import subprocess
import sys
from pathlib import Path


def nm(path, *options):
    return subprocess.check_output(['nm', *options, path], text=True).splitlines()


def gates(obj):
    # Only compiler-emitted external calls get entries. A missing native
    # implementation is a link error, not a runtime fallback.
    imports = sorted(line.split()[-1] for line in nm(obj, '-u'))
    assembly = ['.text', '.code32', '.globl guest_return', 'guest_return:',
                'mov %eax,%edx', 'mov $-1,%eax', 'cross:',
                'ljmp $0x33,$native', '.code64', 'native:', 'jmp *%r15', '.code32']
    symbols = []
    for name in imports:
        if name in ('_GLOBAL_OFFSET_TABLE_', 'stderr'):
            continue
        if not name.isidentifier():
            sys.exit(f'Unexpected guest reference: {name}')
        assembly.extend([f'.globl {name}', name + ':', f'mov ${len(symbols)},%eax', 'call cross'])
        if name in ('sqrtf', 'powf', 'acosf', 'fminf', 'fmaxf'):
            assembly.extend(['push %eax', 'flds (%esp)', 'add $4,%esp'])
        elif name == 'floor':
            assembly.extend(['push %edx', 'push %eax', 'fldl (%esp)', 'add $8,%esp'])
        assembly.append('ret')
        symbols.append('gate_' + name)
    assembly.extend(['.data', '.globl stderr', 'stderr: .long 2', '.section .note.GNU-stack,"",@progbits'])
    Path('calls.S').write_text('\n'.join(assembly) + '\n')
    Path('calls.inc').write_text(''.join(f'extern uint64_t {name}(const uint32_t *);\n' for name in symbols)
                                 + 'static uint64_t (*const services[])(const uint32_t *) = {\n'
                                 + ''.join(f'    {name},\n' for name in symbols) + '};\n')


def exports(image):
    addresses = {name: int(value, 16) for value, kind, name in (line.split() for line in nm(image))}
    names = 'main guest_return frames last_click last_item vehicle host_settings host_verbose'
    with Path('exports.h').open('w') as header:
        for name in names.split():
            print(f'#define GUEST_{name} 0x{addresses[name]:x}u', file=header)
        for name in ('base', 'text_end', 'data', 'end', 'tls', 'tls_init_end', 'tls_end'):
            print(f'#define GUEST_{name.upper()} 0x{addresses["guest_" + name]:x}u', file=header)


if __name__ == '__main__':
    adapter, script, output = (Path(arg).resolve() for arg in sys.argv[1:])
    output.mkdir(exist_ok=True)
    os.chdir(output)
    gates(adapter)
    subprocess.run(['as', '--32', '-o', 'calls.o', 'calls.S'], check=True)
    subprocess.run(['ld', '-m', 'elf_i386', '-z', 'noexecstack', '-T', script,
                    '-o', 'engine', adapter, 'calls.o'], check=True)
    exports('engine')
    subprocess.run(['objcopy', '-O', 'binary', 'engine', 'engine.bin'], check=True)
    subprocess.run(['as', '--64', '-o', 'image.o'], check=True, text=True, input="""
.section .rodata
.globl image_start, image_end
image_start:
.incbin "engine.bin"
image_end:
.section .note.GNU-stack,"",@progbits
""")
