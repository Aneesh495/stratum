#!/usr/bin/env python3
"""Exercise real virtio-blk saturation, reset and batched read failures."""

import errno
from pathlib import Path
import tempfile

from vm import BOOT_IMAGE, boot_profile, command, fresh_disk, running


def profile(merging):
    with fresh_disk() as disk, tempfile.TemporaryDirectory(dir="build") as directory:
        pattern = bytes((i * 17 + (i >> 8)) & 255 for i in range(512))
        with disk.open("r+b") as image:
            image.write(pattern)
            image.seek(56 * 512)
            image.write(bytes((i * 17 + (i >> 8)) & 255 for i in range(3 * 4096)))
        root = Path(directory)
        rules = root / "block-errors.conf"
        rules.write_text(f'[inject-error]\nevent = "read_aio"\nerrno = "{errno.EIO}"\nsector = "64"\n',
                         encoding="ascii")
        boot = boot_profile(BOOT_IMAGE, root, "driver=blk-errors")
        cmd = command(boot, disk, cpus=2, block_debug=rules)
        # QEMU can merge adjacent requests into one backend operation. Exercise
        # the default backend behavior and guaranteed separate completions.
        # https://github.com/qemu/qemu/blob/v8.2.0/hw/block/virtio-blk.c
        if not merging:
            cmd += ["-global", "virtio-blk-device.request-merging=off"]
        mode = "merged" if merging else "unmerged"
        with running(cmd, Path(f"build/drivers/blk-errors-{mode}.log")) as guest:
            guest.expect("Block saturation: 500 cases with completed device reads and full reclamation.", timeout=240)
            guest.expect("Block reset: 500 cases with old queues retired and restored device capacity.", timeout=180)
            guest.expect("Block I/O errors: 1000 device failures with continued reads and no descriptor leaks.", timeout=180)
            try:
                observed = guest.expect("later completions drained, queue reusable.", timeout=60)
                line = observed.decode("ascii", errors="replace").splitlines()[-1]
                print(f"[{mode}] {line}", flush=True)
                if not merging and "prefix=4096," not in line:
                    raise RuntimeError("independent first read did not return its successful prefix")
                if merging and not any(f"prefix={n}," in line for n in (0, 4096)):
                    raise RuntimeError("invalid prefix under backend-dependent request merging")
            except (RuntimeError, TimeoutError):
                print(bytes(guest.transcript[-3000:]).decode("ascii", errors="replace"), flush=True)
                raise
        with disk.open("rb") as image:
            if image.read(512) != pattern:
                raise RuntimeError("driver campaign modified the payload")


def main():
    profile(True)
    profile(False)
    print("[PASS] Both device merging profiles: queue saturation, reset, read errors, exact prefix and reclamation.")


if __name__ == "__main__":
    main()
