"""Build-time only. Store original files in a single solid LZMA stream."""
import hashlib
import io
import lzma
import os
import subprocess
import tempfile
from pathlib import Path
import struct
import sys
import zipfile

paths = {}
for arch, root in zip(("x64","x86"), map(Path, sys.argv[3:5])):
    for path in [root/"MovPlay.exe", root/"MovPlayThumb.dll", *(root/"ffmpeg").iterdir()]:
        if path.is_file():
            paths[path.relative_to(root).as_posix(), arch] = path
archive = io.BytesIO()
with zipfile.ZipFile(archive, "w", zipfile.ZIP_STORED) as z:
    z.writestr(zipfile.ZipInfo("MovPlay.ps1"), Path(sys.argv[2]).read_bytes())
    for (name, arch), path in sorted(paths.items()):
        z.writestr(zipfile.ZipInfo(arch+"/"+name), path.read_bytes())
raw = archive.getvalue()
# Normalize near x86 calls/jumps within 64 KiB blocks. The two allowed high
# bytes encode a signed 25-bit offset. Skipping 5 bytes makes scans reversible.
coded = bytearray(raw)
for base in range(0, len(coded), 65536):
    i = base
    end = min(base+65536, len(coded))
    while i+4 < end:
        if coded[i] in (0xe8,0xe9):
            # Consume every candidate even when its operand is left unchanged.
            if coded[i+4] not in (0,255):
                i += 5
                continue
            target = (struct.unpack_from("<I", coded, i+1)[0]+i+5) & 0x1ffffff
            if target >= 0x1000000:
                target |= 0xfe000000
            struct.pack_into("<I", coded, i+1, target)
            i += 5
        else:
            i += 1
# 7-Zip is optional on the build machine. Ship only the raw LZMA1 stream.
tool = Path(os.environ["ProgramFiles"]) / "7-Zip" / "7z.exe"
if tool.is_file():
    lc = 8
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        (folder/"input").write_bytes(coded)
        subprocess.run([str(tool), "a", "-t7z", "-mhc=off", "-mmt=2",
                        f"-m0=LZMA:d=16m:lc={lc}:pb=0:fb=273:mc=512",
                        "single.7z", "input"], cwd=work, check=True, stdout=subprocess.DEVNULL)
        data = (folder/"single.7z").read_bytes()
        # One file, one coder, no encoded header. The next-header offset is
        # relative to the 32-byte signature header. Setup verifies the raw hash.
        size, header = struct.unpack_from("<QQ", data, 12)
        if not size or size + header + 32 != len(data):
            raise ValueError("Unexpected 7z layout")
        block = data[32:32+size]
else:
    lc = 4
    block = lzma.compress(coded, format=lzma.FORMAT_RAW, filters=[
        dict(id=lzma.FILTER_LZMA1, dict_size=1 << 24, lc=lc, lp=0, pb=0, nice_len=192)])
Path(sys.argv[1]).write_bytes(struct.pack("<IB", len(raw), lc) + hashlib.sha256(raw).digest() + block)
print("files", len(paths)+1, "archive", len(raw), "compressed", len(block))
