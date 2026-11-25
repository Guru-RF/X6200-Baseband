#!/usr/bin/env python3
"""Execute the actual Cortex-M7 portable adapter and DSP in synthetic memory.

Requires optional unicorn/pyelftools plus the optional test-arm build. No OEM
firmware, hook, target address or radio access. Unicorn is not cycle accurate;
host agreement does not validate X6200 signal units, ISR timing or RF output.
"""
import argparse
import ctypes
import math
from pathlib import Path
import struct

try:
    from elftools.elf.elffile import ELFFile
    from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_PROT_READ, UC_PROT_EXEC
    from unicorn import arm_const as arm
except ImportError as error:
    raise SystemExit('Install optional unicorn and pyelftools to run test-arm') from error

SIM_CODE, SIM_RAM = 0x01000000, 0x02000000
RETURN, STACK, SAMPLE = SIM_CODE + 0x100, SIM_RAM + 0x7F000, SIM_RAM + 0x70000
COOKIE = 0x54584C42


class Arm:
    def __init__(self, elf_path):
        # Unicorn 2.1.4's MCLASS frontend rejects the DP conversions in the
        # selected fpv5-d16 libm. Thumb mode with its Cortex-M7 CPU executes the
        # same binary including those instructions. No exception/ISR behavior
        # is exercised or claimed by this synchronous function-call test.
        self.cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        self.cpu.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_M7)
        self.cpu.mem_map(SIM_CODE, 0x200000)
        self.cpu.mem_map(SIM_RAM, 0x80000)
        self.cpu.mem_map(0xE000E000, 0x1000)
        self.cpu.mem_write(0xE000ED88, struct.pack('<I', 0xF00000))
        self.cpu.reg_write(arm.UC_ARM_REG_C1_C0_2, 0xF00000)
        self.cpu.reg_write(arm.UC_ARM_REG_FPEXC, 0x40000000)
        # Establish FPU access in Unicorn before making hard-float calls.
        self.cpu.mem_write(SIM_CODE + 0x200, bytes.fromhex('b0ee400a'))
        self.cpu.emu_start(SIM_CODE + 0x201, SIM_CODE + 0x204)
        with elf_path.open('rb') as incoming:
            elf = ELFFile(incoming)
            if elf['e_machine'] != 'EM_ARM' or elf['e_type'] != 'ET_EXEC':
                raise ValueError('expected the linked synthetic ARM test ELF')
            self.symbols = {s.name: s['st_value']
                            for s in elf.get_section_by_name('.symtab').iter_symbols()}
            for segment in elf.iter_segments():
                if segment['p_type'] != 'PT_LOAD' or not segment['p_filesz']:
                    continue
                start, end = segment['p_vaddr'], segment['p_vaddr'] + segment['p_memsz']
                if not (SIM_CODE <= start <= end <= SIM_CODE + 0x200000 or
                        SIM_RAM <= start <= end <= SIM_RAM + 0x80000):
                    raise ValueError('test ELF escapes synthetic memory')
                self.cpu.mem_write(start, segment.data())
        self.cpu.mem_protect(SIM_CODE, 0x200000, UC_PROT_READ | UC_PROT_EXEC)

    def call(self, name, *args):
        self.cpu.reg_write(arm.UC_ARM_REG_SP, STACK)
        self.cpu.reg_write(arm.UC_ARM_REG_LR, RETURN | 1)
        for n, value in enumerate(args):
            self.cpu.reg_write(getattr(arm, f'UC_ARM_REG_R{n}'), value)
        self.cpu.emu_start(self.symbols[name] | 1, RETURN, count=1_000_000)
        if (self.cpu.reg_read(arm.UC_ARM_REG_PC) != RETURN or
                self.cpu.reg_read(arm.UC_ARM_REG_SP) != STACK):
            raise AssertionError(f'{name} failed to return with a balanced stack')
        return self.cpu.reg_read(arm.UC_ARM_REG_R0)

    def audio(self, value):
        self.cpu.mem_write(SAMPLE, struct.pack('<f', value))
        self.call('arm_test_audio', SAMPLE)
        return struct.unpack('<f', self.cpu.mem_read(SAMPLE, 4))[0]

    def iq(self, i, q):
        self.cpu.mem_write(SAMPLE, struct.pack('<ff', i, q))
        self.call('arm_test_iq', SAMPLE, SAMPLE + 4)
        return struct.unpack('<ff', self.cpu.mem_read(SAMPLE, 8))


class Host:
    def __init__(self, library):
        self.library = ctypes.CDLL(str(library.resolve()))
        for name in ('arm_test_init', 'arm_test_publish', 'arm_test_begin', 'arm_test_read'):
            getattr(self.library, name).restype = ctypes.c_uint
        for name in ('arm_test_audio', 'arm_test_iq'):
            function = getattr(self.library, name)
            function.restype = None
            function.argtypes = [ctypes.POINTER(ctypes.c_float)] * (2 if name.endswith('_iq') else 1)

    def call(self, name, *args):
        return getattr(self.library, name)(*args)

    def audio(self, value):
        sample = ctypes.c_float(value)
        self.library.arm_test_audio(ctypes.byref(sample))
        return sample.value

    def iq(self, i, q):
        i, q = ctypes.c_float(i), ctypes.c_float(q)
        self.library.arm_test_iq(ctypes.byref(i), ctypes.byref(q))
        return i.value, q.value


def verify(elf, library):
    actual, reference = Arm(elf), Host(library)

    def both(name, *args, expect=None):
        result = actual.call(name, *args)
        expected = reference.call(name, *args)
        if expect is not None:
            assert result == expected == expect, (name, result, expected, expect)
        elif name not in ('arm_test_arm', 'arm_test_hold_publication', 'arm_test_commit_publication'):
            assert result == expected, (name, result, expected)
        return result

    both('arm_test_init', expect=1)
    both('arm_test_publish', 0, expect=1)
    both('arm_test_read', 3, expect=2)  # successful LDREX/STREX publication
    both('arm_test_begin', 16, expect=0)  # published configuration cannot arm
    both('arm_test_read', 0, expect=0)
    both('arm_test_arm', COOKIE)
    both('arm_test_begin', 16, expect=1)
    both('arm_test_read', 4, expect=1)
    both('arm_test_hold_publication')
    both('arm_test_publish', 1, expect=0)  # busy atomic mailbox, no spinning
    both('arm_test_begin', 16, expect=0)
    both('arm_test_commit_publication')
    both('arm_test_begin', 16, expect=1)
    both('arm_test_read', 4, expect=1)  # duplicate edges need no filter callback
    both('arm_test_begin', 17, expect=0)
    maximum_audio_error = maximum_iq_error = 0.0
    maximum_audio_output = maximum_iq_output = 0.0
    for lsb in (False, True):
        both('arm_test_begin', 17 | (2 if lsb else 0), expect=0)
        for n in range(1024):
            t = n / 48000
            audio = .004 * math.sin(2 * math.pi * 700 * t)
            a, b = actual.audio(audio), reference.audio(audio)
            assert math.isfinite(a) and math.isfinite(b)
            maximum_audio_error = max(maximum_audio_error, abs(a - b))
            maximum_audio_output = max(maximum_audio_output, abs(a))
            i = 1.3 * math.cos(2 * math.pi * 1300 * t)
            q = 1.3 * math.sin(2 * math.pi * 1300 * t)
            iq_a, iq_b = actual.iq(i, q), reference.iq(i, q)
            assert all(math.isfinite(v) for v in iq_a + iq_b)
            maximum_iq_error = max(maximum_iq_error, *(abs(x - y) for x, y in zip(iq_a, iq_b)))
            maximum_iq_output = max(maximum_iq_output, *(abs(x) for x in iq_a))
    assert maximum_audio_error < 1e-7, maximum_audio_error
    assert maximum_iq_error < 2e-4, maximum_iq_error
    assert maximum_audio_output > 1e-4 and maximum_iq_output > .5
    assert actual.audio(float('nan')) == reference.audio(float('nan')) == 0
    assert actual.iq(float('inf'), 1) == reference.iq(float('inf'), 1) == (0, 0)
    both('arm_test_publish', 1, expect=1)
    before = both('arm_test_read', 1)
    both('arm_test_begin', 17, expect=0)  # configuration frozen while TX
    both('arm_test_read', 1, expect=before)
    both('arm_test_begin', 16, expect=1)
    both('arm_test_read', 4, expect=2)
    both('arm_test_begin', 21, expect=0)  # nonvoice mode bypass
    assert actual.iq(2, 3) == reference.iq(2, 3) == (2, 3)
    both('arm_test_begin', 25, expect=0)  # unexpected sample rate bypass
    assert actual.audio(.25) == reference.audio(.25) == .25
    both('arm_test_arm', 0)
    both('arm_test_begin', 24, expect=0)  # defer restore at mismatched rate
    both('arm_test_read', 4, expect=2)
    both('arm_test_begin', 16, expect=4)  # baseline restoration in RX
    both('arm_test_read', 4, expect=3)
    both('arm_test_read', 0, expect=0)
    print('Synthetic Cortex-M7 execution passed: 2048 audio + 2048 I/Q samples at 48kHz; '
          f'max host differences audio={maximum_audio_error:.3g}, IQ={maximum_iq_error:.3g}.')
    print('Atomic publication/gates/transitions passed. No target timing, signal-unit or RF validation.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--elf', type=Path, required=True)
    parser.add_argument('--host-library', type=Path, required=True)
    args = parser.parse_args()
    verify(args.elf, args.host_library)


if __name__ == '__main__':
    main()
