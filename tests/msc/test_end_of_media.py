"""Read-only Linux test for #139. Use an unmounted whole disk in USB Mass mode.

Run: python3 tests/msc/test_end_of_media.py /dev/sdX
Afterwards eject the disk and check that the normal USB profile returns.
"""

import mmap
import os
from pathlib import Path
import stat
import sys
import time


def check_reads(read, sectors):
    # The affected card first failed 264 sectors before the end, after probing
    # the last 4 KiB. Compare with the same seek from the preceding 4 KiB.
    targets = (sectors - 264, 0, 65536, 65544)
    expected = {lba: read(lba, 8) for lba in targets if 0 <= lba <= sectors - 16}

    def seek_back():
        for lba, data in expected.items():
            if read(lba, 8) != data:
                raise RuntimeError(f"Data mismatch at LBA {lba}")

    before = read(sectors - 16, 8)
    seek_back()
    tail = read(sectors - 8, 8)
    seek_back()
    time.sleep(17)
    seek_back()

    if read(sectors - 1, 1) != tail[-512:]:
        raise RuntimeError("Last sector differs from the end of the 4 KiB read")
    seek_back()
    if read(sectors - 16, 16) != before + tail:
        raise RuntimeError("Inconsistent data across the final 4 KiB boundary")
    seek_back()


def probe(path):
    # Bypass the Linux page cache so repeated reads reach the firmware.
    fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    try:
        info = os.fstat(fd)
        device = Path(f"/sys/dev/block/{os.major(info.st_rdev)}:{os.minor(info.st_rdev)}")
        if not stat.S_ISBLK(info.st_mode) or (device / "partition").exists():
            raise ValueError("Expected a whole block device")
        if int((device / "queue/logical_block_size").read_text()) != 512:
            raise ValueError("Expected 512-byte logical sectors")
        sectors = int((device / "size").read_text())
        if sectors < 16:
            raise ValueError("Device too small for the test")

        with mmap.mmap(-1, 16 * 512) as buf:
            def read(lba, count):
                print(f"Reading {count} sector(s) at LBA {lba}", flush=True)
                size = count * 512
                if os.preadv(fd, [memoryview(buf)[:size]], lba * 512) != size:
                    raise OSError(f"Short read at LBA {lba}")
                return buf[:size]

            check_reads(read, sectors)
    finally:
        os.close(fd)
    print("End-of-media reads and seeks passed")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} /dev/sdX")
    probe(sys.argv[1])
