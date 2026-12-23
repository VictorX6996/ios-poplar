"""Compress the final staged archive in a SWEETXNU payload."""
import argparse
import struct
from pathlib import Path
import lz4.block

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
data = args.source.read_bytes()
magic, version, count = struct.unpack_from("<8sII", data)
if magic != b"SWEETXNU" or version != 1 or not count:
    raise SystemExit("Expected a version 1 SWEETXNU payload")
entry = 0x2A8 + (count - 1) * 32
address, capacity, offset, size = struct.unpack_from("<4Q", data, entry)
adt_offset, adt_size = struct.unpack_from("<2Q", data, 0x20)
if offset + size > len(data) or adt_offset < offset + size or adt_offset + adt_size > len(data):
    raise SystemExit("Invalid stage or ADT range")
stage = data[offset:offset + size]
compressed = lz4.block.compress(stage, store_size=False)
if lz4.block.decompress(compressed, uncompressed_size=size) != stage:
    raise SystemExit("Compression verification failed")
result = bytearray(data[:offset])
result.extend(compressed)
result.extend(bytes(-len(result) % 16))
new_adt = len(result)
result.extend(data[adt_offset:adt_offset + adt_size])
result.extend(bytes(-len(result) % 16))
struct.pack_into("<I", result, 8, 2)
struct.pack_into("<Q", result, 0x20, new_adt)
struct.pack_into("<Q", result, entry + 24, len(compressed))
args.output.write_bytes(result)
print(f"Stage {size} -> {len(compressed)} bytes, payload {len(result)} bytes")
