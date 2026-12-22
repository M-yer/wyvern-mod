"""Verify docs/abi/layout-1.26.70.json against all 4 MCPE ARM64 binaries (52/60/66/70)."""
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from inspect_rd import Image


def h(val: str) -> int:
    return int(val, 16)


def verify_70(spec: dict) -> None:
    lib = Image('70')
    assert lib.id == spec['gnu_build_id'], f"build id mismatch: {lib.id}"
    assert len(lib.slots) == spec['vtable_slot_count'] == 59

    # 1. Verify all 59 GL vtable slot VAs and function sizes
    for entry in spec['vtable_slots']:
        idx = entry['slot']
        va = h(entry['va_70'])
        assert lib.slots[idx] == va, f"slot {idx}: got {lib.slots[idx]:#x}, expected {va:#x}"
        a, b = lib.span(va)
        assert a == va, f"slot {idx}: span start {a:#x} != {va:#x}"
        assert (b - a) == entry['size'], f"slot {idx}: size {b-a} != {entry['size']}"

    # 2. Verify command executor & 40-entry jump table (opcodes 1..40)
    assert lib.executor() == h(spec['landmarks']['context_exec_commands'])
    jtab = h(spec['landmarks']['cmd_jump_table'])
    base = 0x135b2570
    assert len(spec['command_opcodes']) == 41
    for op in range(1, 41):
        off = lib.read('H', jtab + (op - 1) * 2)
        tgt = base + (off << 2)
        assert lib.executor() <= tgt < lib.span(lib.executor())[1], f"bad jtab target for op {op}"

    # 3. Verify UniformBuffer size table at 0x25b1108
    utab = h(spec['landmarks']['uniform_size_table'])
    got_sizes = [lib.read('I', utab + i * 4) for i in range(6)]
    assert got_sizes == spec['uniform_buffer']['type_sizes'], f"uniform sizes {got_sizes}"

    # 4. Verify key evidence VAs disassemble cleanly and reference expected offsets
    checks = [
        (0x135d04b0, 'mov', '#7'),          # slot 2 getRendererType == 7 (OpenGLES)
        (0x135ce3b4, 'ldr', '#0x110'),      # View::rect
        (0x135ce3c8, 'ldr', '#0x118'),      # View::scissor
        (0x135ce3f4, 'ldrh', '#0x10e'),     # View::clear.flags
        (0x135cc1cc, 'ldrh', '#0x230'),     # View::fbh
        (0x135cc5b0, 'ldp', '#0x20'),       # RenderDraw::stateFlags / stencil
        (0x135ce108, 'ldp', '#0x44'),       # RenderDraw::numIndices / indexSize
        (0x135ce0cc, 'ldrh', '#0x78'),      # RenderDraw::indirectBuffer
        (0x135cf1f0, 'ldrh', '#0xc'),       # RenderCompute::indirectBuffer
        (0x135cf21c, 'ldp', '#0x10'),       # RenderCompute::numX / numY
        (0x135cd974, 'ldr', '#0xc'),        # Binding::stageBitmask
        (0x135cda14, 'ldrh', '#0xa'),       # Binding::idx
        (0x135cd968, 'ldrb', '#0x13'),      # Binding::type
        (0x135b3f40, 'cmp', '#1'),          # UniformType::End == 1
    ]
    for va, exp_m, exp_sub in checks:
        insns = list(lib.code(va, va + 4))
        assert len(insns) == 1, f"no insn at {va:#x}"
        _, _, m, op = insns[0]
        assert m == exp_m and exp_sub in op, f"{va:#x}: got `{m} {op}`, expected `{exp_m}` containing `{exp_sub}`"
    print(f"[PASS] 1.26.70.3: 59 vtable slots, 41 command opcodes, UniformBuffer table, and {len(checks)} evidence VAs verified.")


def verify_cross_build(spec: dict) -> None:
    expected_exec_slots = [
        2, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26,
        27, 31, 32, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 49, 50,
        56, 57, 58,
    ]
    for b, info in spec['cross_build_comparison'].items():
        lib = Image(b)
        assert lib.id.startswith(info['build_id_prefix']), f"{b}: id {lib.id}"
        assert len(lib.slots) == 59, f"{b}: slot count {len(lib.slots)}"
        # Verify executor calls identical 37 vtable slots and 40-entry jtab (cmp w9, #0x27)
        ea, eb = lib.span(lib.executor())
        eins = list(lib.code(ea, eb))
        assert any(m == 'cmp' and '#0x27' in op for _, _, m, op in eins[:100]), f"{b}: missing 40-entry jtab"
        slots = set()
        for k, (va, _, m, op) in enumerate(eins):
            if m == 'blr':
                reg = op.strip()
                for j in range(k - 1, max(-1, k - 10), -1):
                    jm, jop = eins[j][2], eins[j][3]
                    if jm == 'ldr' and jop.startswith(reg + ', [') and '#0x' in jop:
                        off = int(jop.split('#0x')[1].split(']')[0], 16)
                        if off % 8 == 0 and off <= 0x1d0:
                            slots.add(off // 8)
                        break
            elif m == 'ldr' and ', #0x88]' in op:
                slots.add(17)
        assert sorted(slots) == expected_exec_slots, f"{b}: slots {sorted(slots)}"

        # Verify Frame cmdPre & cmdPost offsets in Context::renderFrame
        ra, rb = lib.span(lib.render)
        rins = list(lib.code(ra, rb))
        pre_hi = h(info['frame_cmd_pre']) >> 12
        post_hi = h(info['frame_cmd_post']) >> 12
        assert any(m == 'add' and f'#{pre_hi:#x}, lsl #12' in op for _, _, m, op in rins), f"{b}: cmdPre {pre_hi:#x}"
        assert any(m == 'add' and f'#{post_hi:#x}, lsl #12' in op for _, _, m, op in rins), f"{b}: cmdPost {post_hi:#x}"

        # Verify View::clear.flags and View::rect in GL::submit
        sa, sb = lib.span(lib.slots[51])
        sins = list(lib.code(sa, sb))
        cf_off = h(info['view_clear_flags'])
        rect_off = h(info['view_rect'])
        fbh_off = h(info['view_fbh'])
        assert any(m == 'ldrh' and f'#{cf_off:#x}]' in op for _, _, m, op in sins), f"{b}: clear.flags {cf_off:#x}"
        assert any(m == 'ldr' and f'#{rect_off:#x}]' in op for _, _, m, op in sins), f"{b}: view.rect {rect_off:#x}"
        assert any(m == 'ldrh' and f'#{fbh_off:#x}]' in op for _, _, m, op in sins), f"{b}: view.fbh {fbh_off:#x}"

        print(f"[PASS] {info['version']} ({b}): 59 slots, 37 executor slots, cmdPre={info['frame_cmd_pre']}, View stride={info['view_stride']}, Bind stride={info['render_bind_stride']}.")


def main() -> None:
    root = Path(__file__).resolve().parents[2]
    spec = json.loads((root / 'docs/abi/layout-1.26.70.json').read_text())
    verify_70(spec)
    verify_cross_build(spec)
    print("ALL ABI VERIFICATION CHECKS PASSED.")


if __name__ == '__main__':
    main()
