#!/usr/bin/env python3
"""Serialize separately licensed Linux PHY settings as a data payload."""
import argparse
from pathlib import Path
import re
import struct
parser=argparse.ArgumentParser(__doc__)
parser.add_argument("source",type=Path)
parser.add_argument("output",type=Path)
args=parser.parse_args()
entries=[(int(a,16),int(b,16)) for a,b in re.findall(r"\{(0x[0-9a-f]+), (0x[0-9a-f]+)\}",args.source.read_text())]
if not entries or len(entries)>512 or len({a for a,b in entries})!=len(entries):
    parser.error("invalid PHY register table")
if any(a&3 or a>=0x2000 or b>255 for a,b in entries):
    parser.error("PHY register or value out of bounds")
args.output.write_bytes(struct.pack("<4sHH",b"QMP1",len(entries),1)+b"".join(struct.pack("<HH",a,b) for a,b in entries))
