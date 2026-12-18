#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Make a flat product resource of ATI's Mac OS 9 drivers from the verified eMac (ATI) driver image."""
import plistlib
import runpy
import struct
import sys
from pathlib import Path

hfs = runpy.run_path(str(Path(__file__).with_name("extract-3dfx-driver.py")))
check, span, u16, u32 = hfs["check"], hfs["span"], hfs["u16"], hfs["u32"]
# emac-ati-drivers.img (in emac-ati-drivers-img.sit): the raw HFS volume with the ATI drivers the eMac (ATI) 1.0 GHz
# shipped with - ATI Graphics Accelerator 5.6.5, ATI Driver Update 2.4.4, ATI Radeon 3D Accelerator 6.4.7, ATI 8500 3D
# Accelerator 7.0.7, ATI Resource Manager 3.1.6. The owner's Mac OS 9 with this set: hardware OpenGL and RAVE on the
# Radeon 9000 (b6-130t).
IMAGE = "68e6b08d466519c29426b41a0081d7357c90f7bae49d06de2832b9b26fdd0583"
FILES = ("ATI 3D Accelerator", "ATI 8500 3D Accelerator", "ATI Driver Update", "ATI Graphics Accelerator",
         "ATI MPP Manager", "ATI Radeon 3D Accelerator", "ATI Rage 128 3D Accelerator", "ATI Resource Manager",
         "ATI Video Accelerator")
volume = hfs["verified"](Path(sys.argv[1]).read_bytes(), IMAGE, "eMac ATI driver image")
mdb = span(volume, 1024, 512)
check(mdb[:2] == b"BD", "expected HFS Standard")
block, start = u32(mdb, 20), 512 * u16(mdb, 28)


def fork(record, offset, length):  # inline extents only, as on this image
    buf = bytearray()
    for j in range(3):
        first, n = struct.unpack_from(">HH", record, offset + 4 * j)
        buf.extend(span(volume, start + first * block, min(length - len(buf), n * block)))
        if len(buf) == length:
            return bytes(buf)
    raise ValueError("overflow extents in approved media")


archive = {}
for rec in hfs["catalog_leaves"](fork(mdb, 150, u32(mdb, 146))):
    name = span(rec, 7, rec[6]).decode("mac_roman")
    record = rec[(rec[0] + 2) & ~1:]
    if u32(rec, 2) == 2 and record[0] == 2 and name in FILES:   # a file in the volume's top folder
        archive[name] = dict(data=fork(record, 74, u32(record, 26)), resource=fork(record, 86, u32(record, 36)),
                             finder=record[4:20] + record[56:72])
check(set(archive) == set(FILES), "unexpected driver set: " + ", ".join(sorted(archive)))
Path(sys.argv[2]).write_bytes(plistlib.dumps(archive, fmt=plistlib.FMT_BINARY))
