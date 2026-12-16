"""Static recompiler for the release main and Single Player menu handlers."""
import struct
import sys
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_OP_IMM

from catalog import IMAGE_BASE, verified_image


# Preserve both the receiver and stack arguments at each thiscall boundary.
ARITY = {
    0x43BE20: 0, 0x43BED0: 0, 0x43B5D0: 2, 0x4295D0: 0, 0x429820: 3,
    0x429A60: 1, 0x4298B0: 2, 0x441940: 0, 0x441220: 1, 0x429AC0: 1,
    0x43CB80: 1, 0x43CBF0: 1, 0x4B1800: 1, 0x48D740: 2,
}


def lift(image, name, start, end, *, live=False):
    decoder = Cs(CS_ARCH_X86, CS_MODE_32)
    decoder.detail = True
    code = list(decoder.disasm(image[start - IMAGE_BASE:end - IMAGE_BASE], start))
    if not code or code[-1].address + code[-1].size != end:
        raise ValueError(f'incomplete decode at {start:#x}')
    branches = {'je': '==', 'jne': '!=', 'ja': '>', 'jl': '<'}
    labels = {i.operands[0].imm for i in code if i.mnemonic in branches}
    # Guest object references are opaque 32-bit identities, never host pointers.
    locations = {
        'dword ptr [esp + 4]': 'event', 'dword ptr [esp + 8]': 'item',
        'dword ptr [ecx + 0x3b0]': 's->ticks', 'dword ptr [0x88d2fc]': 's->dialog',
        'dword ptr [0x8aaa24]': 's->app', 'byte ptr [0x93442c]': 's->quit',
        'dword ptr [edx]': 's->callback', 'dword ptr [0x8fca9c]': 's->mode',
    }
    args = 'uint32_t event' if name == 'menu_reply' else 'uint32_t event, uint32_t item'
    receiver = 'SINGLE_PANEL' if name == 'single_event' else 'MAIN_PANEL'
    if live:
        # In the port the recovered methods operate directly on the engine's
        # i386 objects. Unlike the inspector, calls have immediate side effects.
        locations.update({
            'dword ptr [ecx + 0x3b0]': 'GUEST32(ecx + 0x3b0)',
            'dword ptr [0x88d2fc]': 'GUEST32(0x88d2fc)',
            'dword ptr [0x8fca9c]': 'GUEST32(0x8fca9c)',
            'dword ptr [edx]': 'GUEST32(edx)',
        })
        print(f'static void THISCALL {name}(uint32_t ecx, {args}, uint32_t extra)\n{{')
        print('    uint32_t eax' + (', edx;' if name == 'menu_event' else ';'))
        print('    if (event == 12) {')
        print(f'        host_crash_menu({int(name == "single_event")}, item);')
        print(f'        host_log("{name} item=%u\\n", item);')
        print('    }')
    else:
        print(f'static void {name}(Trace *s, {args})\n{{')
        print(f'    uint32_t eax, ecx = {receiver}' + (', edx;' if name == 'menu_event' else ';'))
    stack = []
    comparison = None
    count = None
    for n, ins in enumerate(code):
        pc, op = ins.address, ins.mnemonic
        operands = ins.op_str.split(', ')
        x, *tail = [locations.get(v, v) for v in operands]
        y = tail[0] if tail else None
        if pc in labels:
            print(f'L{pc:x}:')
        if op == 'mov' and x == y:  # register self-move padding before a jump table
            continue
        if op == 'mov' and y == 'dword ptr [ecx]' and code[n + 1].mnemonic == 'jmp':
            # Final app->vtable[slot] tail call: record the slot, not a host address.
            slot = code[n + 1].operands[0].mem.disp
            line = f's->notify = {slot:#x};'
        elif op == 'mov':
            line = f'{x} = {y};'
        elif op == 'lea' and y == '[eax + 0x1cc]':
            line = f'{x} = eax + 0x1cc;'
        elif op in ('dec', 'inc', 'sub', 'add'):
            sign = '-' if op in ('dec', 'sub') else '+'
            line = f'{x} {sign}= {y or 1};'
            comparison = (x, '0')
        elif op in ('cmp', 'test') and (op == 'cmp' or x == y):
            comparison = (x, '0' if op == 'test' else y)
            continue
        elif op in branches and comparison:
            lhs, rhs = comparison
            if op == 'jl':
                lhs = '(int32_t)' + lhs
            line = f'if ({lhs} {branches[op]} {rhs}) goto L{ins.operands[0].imm:x};'
            comparison = None
        elif op == 'jmp' and x == 'dword ptr [eax + 0x28]':
            line = 'return;'
        elif op == 'jmp' and ins.operands[0].mem.scale == 4 and code[n - 2].mnemonic == 'cmp':
            count = code[n - 2].operands[1].imm + 1
            table = ins.operands[0].mem.disp
            targets = struct.unpack_from(f'<{count}I', image, table - IMAGE_BASE)
            labels.update(targets)
            print('    switch (eax) {')
            for index, address in enumerate(targets):
                print(f'    case {index}: goto L{address:x};')
            line = '}'
        elif op == 'push' and ins.operands[0].type == CS_OP_IMM:
            stack.append(x)
            continue
        elif op == 'call' and ins.operands[0].type == CS_OP_IMM and ARITY.get(ins.operands[0].imm) == len(stack):
            if live:
                params = ', '.join(['ecx', *reversed(stack)])
                line = f'((Method{len(stack)}){x})({params});'
            else:
                args = ', '.join(stack[::-1] + ['0'] * (3 - len(stack)))
                line = f'record(s, {x}, ecx, {args});'
            stack.clear()
        elif op == 'ret' and not stack:
            line = 'return;'
        else:
            raise ValueError(f'unmapped instruction/ABI at {pc:#x}: {op} {ins.op_str}')
        print(f'    {line}')
    print('}')
    return count


def main():
    image = verified_image(Path(sys.argv[1]))
    live = sys.argv[2:] == ['--live']

    def word(va):
        return struct.unpack_from('<I', image, va - IMAGE_BASE)[0]

    # The two objects must agree with the manager-relative registrations,
    # not just the immediate receivers found in the event handlers.
    main, single = word(0x495692), word(0x4958B2)
    if main - word(0x4919C6) != single - word(0x491B80) or word(0x499206) != main:
        raise ValueError('inconsistent frontend panel receivers')
    print(f'enum {{ MAIN_PANEL = {main:#x}, SINGLE_PANEL = {single:#x} }};')
    for name, ctor, branch, helper in [('menu', 0x490803, 0x495884, 0x4953E0),
                                        ('single', 0x4913EA, 0x49917B, 0x498FE0)]:
        vtable = word(ctor)
        count = lift(image, name + '_event', word(vtable + 0x18), word(branch), live=live)
        if live:
            print(f'enum {{ {name.upper()}_EVENT_SLOT = {vtable + 0x18:#x} }};')
        # Normal initialization path: each helper takes (control ID, out slot).
        # The main panel's optional diagnostic widgets precede these calls.
        start = word(vtable + 4)
        decoder = Cs(CS_ARCH_X86, CS_MODE_32)
        decoder.detail = True
        ids = []
        item = None
        for ins in decoder.disasm(image[start - IMAGE_BASE:start - IMAGE_BASE + 512], start):
            if ins.mnemonic == 'ret':
                break
            if ins.mnemonic == 'push' and ins.operands[0].type == CS_OP_IMM:
                item = ins.operands[0].imm
            if ins.mnemonic == 'call' and ins.operands[0].imm == helper:
                if item is None or item != len(ids):
                    raise ValueError(f'unexpected control order at {ins.address:#x}')
                ids.append(item)
                item = None
        if len(ids) != count:
            raise ValueError(f'{name} initialization and event table disagree')
        print(f'enum {{ {name.upper()}_BUTTONS = {len(ids)} }};')
    if not live:
        lift(image, 'menu_reply', word(0x49598C), 0x4956B2)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(str(error))
