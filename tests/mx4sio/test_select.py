#!/usr/bin/env python3
"""Run the MX4SIO PIO programs cycle by cycle against SIO2-style transfers.

SPI mode 3 (CLK idles high), five PIO cycles per half clock (240 MHz PIO,
24 MHz SIO2). Checks CMD capture, DAT gating, and the writer's one-byte
look-ahead and fill across short /ATT gaps and deselected clocks.
Ideal edges: no pin delays, DMA or electrical timing.
"""

from collections import deque
from pathlib import Path


SOURCE = Path(__file__).resolve().parents[2] / "src/mx4sio/mx4sio_spi.pio"
MASK = (1 << 32) - 1


class Machine:
    def __init__(self, name, source):
        self.name = name
        self.code = []
        self.labels = {}
        self.wrap_start = 0
        self.wrap_end = None
        for line in source.splitlines():
            line = line.split(";", 1)[0].strip().removeprefix("public ")
            if line == ".wrap_target":
                self.wrap_start = len(self.code)
            elif line == ".wrap":
                self.wrap_end = len(self.code) - 1
            elif line.endswith(":"):
                self.labels[line[:-1]] = len(self.code)
            elif line and not line.startswith("."):
                self.code.append(line.replace(",", "").split())
        self.pc = 0
        self.x = MASK
        self.y = 0
        self.osr = MASK
        self.in_byte = self.in_bits = 0
        self.dat = 1
        self.output_enabled = False
        self.tx = deque()
        self.rx = []

    def step(self, pins):
        op, *args = self.code[self.pc]
        next_pc = self.wrap_start if self.pc == self.wrap_end else self.pc + 1
        if op == "wait":
            level, kind, pin = args
            assert kind == "gpio"
            if pins[pin] != int(level):
                return
        elif op == "jmp":
            condition, target = args if len(args) == 2 else ("always", args[0])
            if condition == "always":
                take = True
            elif condition == "pin":
                take = pins["PIN_PSX_SEL"] == 1
            else:
                assert condition == "y--"
                take = self.y != 0
                self.y = (self.y - 1) & MASK
            if take:
                next_pc = self.labels[target]
        elif op == "set":
            target, value = args
            if target == "y":
                self.y = int(value)
            else:
                assert target == "pindirs"
                self.output_enabled = value == "1"
        elif op == "in":
            assert args == ["pins", "1"]
            self.in_byte = (self.in_byte << 1) | pins["PIN_PSX_CMD"]
            self.in_bits += 1
            if self.in_bits == 8:
                self.rx.append(self.in_byte)
                self.in_bits = self.in_byte = 0
        elif op == "out":
            assert args == ["pins", "1"]
            self.dat = self.osr >> 31
            self.osr = (self.osr << 1) & MASK
        elif op == "pull":
            assert args == ["noblock"]
            self.osr = self.tx.popleft() << 24 if self.tx else self.x
        else:
            raise AssertionError(op)
        self.pc = next_pc


def load():
    programs = {}
    for program in SOURCE.read_text().split("% c-sdk", 1)[0].split(".program ")[1:]:
        name, code = program.split("\n", 1)
        programs[name] = Machine(name, code)
    assert set(programs) == {"sdg_reader", "sdg_gate", "sdg_writer"}
    writer = programs["sdg_writer"]
    # sdg_writer_program_init: X = ~0, pull noblock (fill), out pins 1
    writer.osr = (writer.x << 1) & MASK
    writer.dat = 1
    return programs


class Bus:
    def __init__(self, sel=1):
        self.p = load()
        self.sel = sel
        self.clk = 1  # SPI mode 3
        self.cmd = 1
        self.run()

    def run(self, cycles=5):
        pins = {"PIN_PSX_SEL": self.sel, "PIN_PSX_CLK": self.clk, "PIN_PSX_CMD": self.cmd}
        for _ in range(cycles):
            for machine in self.p.values():
                machine.step(pins)

    def select(self, level, cycles=5):
        self.sel = level
        self.run(cycles)

    def byte(self, value, *, end_selection=False):
        writer = self.p["sdg_writer"]
        gate = self.p["sdg_gate"]
        assert writer.pc == writer.labels["boundary"], "writer must rest at boundary between bytes"
        received = 0
        for shift in range(7, -1, -1):
            self.cmd = (value >> shift) & 1
            self.clk = 0  # falling edge: host changes CMD, card has DAT ready
            self.run()
            self.clk = 1  # rising edge: both sides sample
            if self.sel == 0:
                assert gate.output_enabled
                received = (received << 1) | writer.dat
            else:
                assert not gate.output_enabled
            if shift == 0 and end_selection:
                self.sel = 1
            self.run()
        return received

    def transfer(self, data):
        self.select(0)
        out = bytes(self.byte(b) for b in data)
        self.select(1)
        return out


def main():
    bus = Bus()
    reader, writer = bus.p["sdg_reader"], bus.p["sdg_writer"]

    # Idle bus reads 0xFF; a command lands in the reader, nothing else does.
    assert bus.transfer(b"\xff") == b"\xff"
    command = bytes([0x40 | 17, 0, 0, 0, 5, 0x55])
    assert bus.transfer(command) == b"\xff" * 6
    assert bytes(reader.rx) == b"\xff" + command
    reader.rx.clear()

    # A queued response appears one byte after it is queued (look-ahead):
    # the byte in flight was pulled before Core 1 queued R1.
    writer.tx.append(0x00)
    bus.byte(0x42)  # a deselected clock sequence cannot consume R1
    assert reader.rx == []
    assert bus.transfer(b"\xff") == b"\xff"
    assert bus.transfer(b"\xff") == b"\x00"

    # /ATT can pulse high after each byte of a six-byte command. In
    # particular the last MOSI bit must survive /ATT rising with CLK.
    reader.rx.clear()
    writer.tx.extend(b"\x12\x34\x56\x78\x9a")
    response = bytearray()
    for b in command:
        bus.select(0)
        response.append(bus.byte(b, end_selection=True))
        assert not bus.p["sdg_gate"].output_enabled
    assert bytes(reader.rx) == command
    assert response == b"\xff\x12\x34\x56\x78\x9a"

    # A 515-byte frame streamed in SIO2-sized transfers with SEL gaps
    # (2 x 256 via DMA, then 3 PIO bytes) arrives intact and in order.
    frame = bytes([0xFE]) + bytes((i * 7 + 3) & 255 for i in range(512)) + b"\x12\x34"
    writer.tx.extend(frame)
    got = bus.transfer(b"\xff")  # look-ahead byte, then the frame
    got += bus.transfer(b"\xff" * 256)
    got += bus.transfer(b"\xff" * 256)
    got += bus.transfer(b"\xff" * 3)
    assert got == b"\xff" + frame, "frame must survive SEL gaps"

    # Write data across transfers: reader gets every byte, DAT stays 0xFF.
    reader.rx.clear()
    payload = bytes(range(256)) + bytes(range(255, -1, -1))
    assert bus.transfer(b"\xfc") == b"\xff"
    assert bus.transfer(payload[:256]) == b"\xff" * 256
    assert bus.transfer(payload[256:]) == b"\xff" * 256
    assert bytes(reader.rx) == b"\xfc" + payload

    # Busy: Core 1 sets X = 0 and then queues the data response. The byte
    # in flight is the old fill, then the response, then busy until X = ~0.
    writer.x = 0
    writer.tx.append(0xE5)
    polls = b"".join(bus.transfer(b"\xff") for _ in range(4))
    assert polls == b"\xff\xe5\x00\x00", polls.hex()
    writer.x = MASK
    polls = b"".join(bus.transfer(b"\xff") for _ in range(2))
    assert polls == b"\x00\xff", polls.hex()

    # Enabling the firmware in the middle of a selected transfer leaves DAT
    # released and ignores those clocks until a full transaction can start.
    startup = Bus(sel=0)
    startup.clk = 0
    startup.run()
    startup.clk = 1
    startup.run()
    assert not startup.p["sdg_gate"].output_enabled
    assert startup.p["sdg_reader"].in_bits == 0
    startup.select(1)
    assert startup.transfer(command) == b"\xff" * len(command)
    assert bytes(startup.p["sdg_reader"].rx) == command

    print("MX4SIO PIO: mode 3, per-byte SEL gaps, startup, look-ahead and busy fill OK")


if __name__ == "__main__":
    main()
