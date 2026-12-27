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
last_memset = {}


def hook(cpu, pc, size, _):
    dst, src, count = [cpu.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)]
    if pc == addr["card_config_get_max_channels"] & ~1:
        cpu.reg_write(UC_ARM_REG_R0, maximum)
    elif pc == addr["__wrap_memcpy"] & ~1:
        cpu.mem_write(dst, bytes(cpu.mem_read(src, count)))
    elif pc == addr["__wrap_memset"] & ~1:
        last_memset[count] = dst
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

# Execute the linked MMCE read handler against a mock transport and filesystem.
# The same command must be usable immediately after a rejected or truncated read.
def test_mmce_read():
    operation = call("ps2_mmceman_fs_get_op_data")
    cpu.mem_write(addr["ps2_card_backend"], addr["ps2_card_backend_pio_console"].to_bytes(4, "little"))
    incoming, replies = [], []
    cpu.mem_map(0xd0000000, 4096)  # SIO CPUID for debug logging
    outcome = None

    def transport(cpu, pc, size, _):
        arg = cpu.reg_read(UC_ARM_REG_R0)
        if pc == addr["ps2_pio_receive"] & ~1:
            if incoming:
                cpu.mem_write(arg, bytes([incoming.pop(0)]))
                cpu.reg_write(UC_ARM_REG_R0, 2)  # PS2_RECEIVE_OK
            else:
                cpu.reg_write(UC_ARM_REG_R0, 0)  # deselected mid-command
        elif pc == addr["ps2_pio_respond"] & ~1:
            replies.append(arg)
        elif pc == addr["ps2_pio_transactionAborted"] & ~1:
            cpu.reg_write(UC_ARM_REG_R0, int(outcome == "deselect"))
        elif pc == addr["ps2_mmceman_fs_signal_operation"] & ~1:
            assert arg in (0x0e, 0x10, 3)  # validate fd, seek64, read
            result = -1 if outcome == "bad fd" else 0
            cpu.mem_write(operation, result.to_bytes(4, "little", signed=True))
            if arg == 3:
                assert outcome not in ("failed seek", "overflow", "zero", "bad fd")
                ring = last_memset[16]  # 16 one-byte states reset on every read
                if outcome == "timeout":
                    cpu.mem_write(addr["mmceman_timeout_detected"], b"\1")
                else:
                    cpu.mem_write(ring, b"\2" if outcome in ("EOF", "sector EOF") else b"\1")
        elif pc == addr.get("__wrap_printf", 0) & ~1 or pc == addr["sleep_us"] & ~1:
            pass
        else:
            return
        cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

    cpu.hook_add(UC_HOOK_CODE, transport)
    sector_cases = ("failed seek", "overflow", "sector EOF")
    for outcome in ("truncated", "bad fd", "zero", "EOF", "timeout", "deselect", *sector_cases, "success"):
        last_memset.clear()
        incoming[:] = [0, 0, 4, 0, 0, 0, int(outcome != "zero")]
        if outcome == "truncated":
            incoming.pop()
        replies.clear()
        if outcome in sector_cases:
            # The mock seek leaves the file at offset zero, so sector 1 fails.
            count = 0x200000 if outcome == "overflow" else 1
            incoming[:] = [0, 4, 0, 0, int(outcome == "failed seek"), *count.to_bytes(3, "big")]
            call("ps2_mmceman_cmd_fs_read_sector")
        else:
            call("ps2_mmceman_cmd_fs_read")
        if outcome == "success":
            assert replies[-1] == 0 and cpu.mem_read(addr["mmceman_op_in_progress"], 1) == b"\1"
            # Drop the next packet while the handler has an installed callback.
            call("ps2_mmceman_cmd_fs_read")
        elif outcome in ("bad fd", "zero", "EOF", *sector_cases):
            assert replies[-1] == 1, outcome
        for key in ("mmceman_op_in_progress", "mmceman_tx_queued", "mmceman_timeout_detected",
                    "mmceman_callback", "mmceman_transfer_stage"):
            assert not any(cpu.mem_read(addr[key], 4 if key in ("mmceman_callback", "mmceman_transfer_stage") else 1)), (outcome, key)
    print("MMCE file and sector reads, EOF, seek errors, overflow and cancellation passed")


test_mmce_read()
