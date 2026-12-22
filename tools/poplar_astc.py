"""Compare d14g15 ASTC texels with texture2ddecoder (pip install texture2ddecoder)."""
import re
import sys
from pathlib import Path

import texture2ddecoder

count = bad = 0
for path in sys.argv[1:]:
    log = Path(path).read_bytes().replace(b"\0", b"").decode(errors="replace")
    for block, pixels in re.findall(r"ASTC ref=([0-9a-f]{32}) gpu_abgr=([0-9a-f,]{35})", log):
        decoded = texture2ddecoder.decode_astc(bytes.fromhex(block), 4, 4, 4, 4)
        for i, pixel in enumerate(pixels.split(",")):
            b, g, r, a = decoded[i*20:i*20+4]
            gpu = bytes.fromhex(pixel)[::-1]
            ref = bytes((r, g, b, a))
            count += 1
            if max(abs(x-y) for x, y in zip(gpu, ref)) > 1:
                print(path, block, i, "GPU", gpu.hex(), "CPU", ref.hex())
                bad += 1
print("texels", count, "mismatches", bad)
sys.exit(2 if not count else int(bool(bad)))
