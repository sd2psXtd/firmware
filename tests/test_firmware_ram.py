"""Check the linked RAM budget and run mode-transition code from an ARM ELF."""
import sys

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_SP

elf = ELFFile(open(sys.argv[1], "rb"))
symbols = list(elf.get_section_by_name(".symtab").iter_symbols())
addr = {s.name: s["st_value"] for s in symbols if s["st_value"]}
used = addr["__HeapLimit"] - 0x20000000
capacity = addr["__StackLimit"] - 0x20000000
print(f"RAM {used}/{capacity} ({100 * used / capacity:.2f}%)")
assert 0 < used * 5 < capacity * 4, "firmware must leave over 20% of main SRAM free"

cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
cpu.mem_map(0x10000000, 0x1000000)
cpu.mem_map(0x20000000, 0x42000)
cpu.mem_map(0x30000000, 4096)
for seg in elf.iter_segments():
    if seg["p_type"] == "PT_LOAD" and seg["p_filesz"]:
        cpu.mem_write(seg["p_paddr"], seg.data())
data = elf.get_section_by_name(".data")
assert cpu.mem_read(addr["__etext"], data.data_size) == data.data()
cpu.mem_write(addr["__data_start__"], data.data())
cpu.reg_write(UC_ARM_REG_SP, 0x20041ff0)
maximum = 1


def hook(cpu, pc, size, _):
    dst, src, count = [cpu.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)]
    if pc == addr["card_config_get_max_channels"] & ~1:
        cpu.reg_write(UC_ARM_REG_R0, maximum)
    elif pc == addr["__wrap_memcpy"] & ~1:
        cpu.mem_write(dst, bytes(cpu.mem_read(src, count)))
    elif pc == addr["__wrap_memset"] & ~1:
        cpu.mem_write(dst, bytes([src & 255]) * count)
    else:
        return
    cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))


cpu.hook_add(UC_HOOK_CODE, hook)


def call(name, value=0):
    cpu.reg_write(UC_ARM_REG_R0, value)
    cpu.reg_write(UC_ARM_REG_LR, 0x30000001)
    cpu.emu_start(addr[name] | 1, 0x30000000, count=10000)
    assert cpu.reg_read(UC_ARM_REG_PC) == 0x30000000, name
    return cpu.reg_read(UC_ARM_REG_R0)


if "restore_card_workspace" in addr:
    # Simulate the full PS1 image replacing code and workspace, twice.
    code = elf.get_section_by_name(".card_code")
    start, end = addr["__card_scratch_start"], addr["__card_scratch_end"]
    assert addr["cache"] + 24 * 1024 == code["sh_addr"]
    assert code["sh_addr"] + code.data_size == start < end <= addr["cache"] + 128 * 1024
    assert start <= addr["mcio_backupbuf"] <= end - 16384
    for fill in (0x55, 0xaa):
        cpu.mem_write(addr["cache"], bytes([fill]) * (128 * 1024))
        call("restore_card_workspace")
        assert cpu.mem_read(code["sh_addr"], code.data_size) == code.data()
        assert cpu.mem_read(start, end - start) == bytes(end - start)
        assert cpu.mem_read(addr["cache"], 24 * 1024) == bytes([fill]) * (24 * 1024)

# Both managers have a private pending flag. Simulate completion of the
# initial load, then verify single-channel no-ops preserve any later change.
pending = [s["st_value"] for s in symbols if s.name == "needs_update"]
assert len(pending) == 2
for prefix in ("ps1_cardman_", "ps2_cardman_"):
    maximum = 1
    call(prefix + "set_channel", 1)
    for flag in pending:
        cpu.mem_write(flag, b"\0")
    for step in ("next_channel", "prev_channel"):
        call(prefix + step)
        assert call(prefix + "get_channel") == 1
        assert not call(prefix + "needs_update")
    maximum = 2
    call(prefix + "next_channel")
    assert call(prefix + "get_channel") == 2 and call(prefix + "needs_update")
    call(prefix + "next_channel")
    assert call(prefix + "needs_update")
    assert call(prefix + "get_channel") == (1 if "gui_init" in addr else 2)
print("Card workspace and PS1/PS2 channel checks passed")
