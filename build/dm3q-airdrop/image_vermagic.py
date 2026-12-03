"""Extract the loader version string from the actual uncompressed arm64 Image."""
import mmap
import re
import sys
from pathlib import Path

out = Path(sys.argv[1])
release = (out / "include/config/kernel.release").read_bytes().strip()
with (out / "arch/arm64/boot/Image").open("rb") as file:
    with mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as image:
        matches = set(re.findall(rb"\x00(" + re.escape(release) +
                                 rb" [ -~]{0,192}modversions [ -~]{0,48})\x00", image))
if len(matches) != 1:
    raise ValueError("Expected one distinct module loader vermagic in Image")
sys.stdout.write(matches.pop().decode("ascii"))
