"""Makes the ZIP for Nexus from the built DLL and docs/, and checks what is in it.

Run it after build.sh: python -I pack.py
"""
import hashlib
import io
import re
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
VERSION = re.search(r"project\(DlssTextureFix VERSION ([\d.]+)", (ROOT / "src/CMakeLists.txt").read_text("utf-8")).group(1)
DLL = ROOT / "package/SKSE/Plugins/DlssTextureFix.dll"
EXPORTS = {b"SKSEPlugin_Load", b"SKSEPlugin_Query", b"SKSEPlugin_Version"}


def crlf(text):
    return text.replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8-sig")


def file_version(data):
    at = data.find(struct.pack("<I", 0xFEEF04BD))
    high, low = struct.unpack_from("<II", data, at + 8)
    return f"{high >> 16}.{high & 0xFFFF}.{low >> 16}.{low & 0xFFFF}"


dll = DLL.read_bytes()
problems = []
if dll != (ROOT / "build/out/DlssTextureFix.dll").read_bytes():
    problems.append("the packaged DLL is not the one that was built and tested")
if file_version(dll) != VERSION + ".0":
    problems.append(f"the DLL says {file_version(dll)}, CMakeLists.txt {VERSION}")
problems += [f"{name.decode()} is not exported" for name in EXPORTS if name + b"\0" not in dll]
if f"DlssTextureFix {VERSION}\0".encode() not in dll:
    problems.append("the log names another version")
if re.search(rb"(?i)[a-z]:\\[^\0]*\.(pdb|cpp|c|h)\b|users\\", dll):
    problems.append("the DLL holds a path of this PC")

licences = (ROOT / "docs/LICENSES.txt").read_text("utf-8") + (ROOT / "src/minhook/LICENSE.txt").read_text("utf-8")
for needed in ("Tsuda Kageyu", "Vyacheslav Patkov"):
    if needed not in licences:
        problems.append(f"the licence of {needed} is missing")
if problems:
    sys.exit("NOT PACKED\n" + "\n".join(problems))

files = {
    "SKSE/Plugins/DlssTextureFix.dll": dll,
    "Docs/DlssTextureFix/README.txt": crlf((ROOT / "docs/README.txt").read_text("utf-8")),
    "Docs/DlssTextureFix/LICENSES.txt": crlf(licences),
}
buffer = io.BytesIO()
with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    for name, data in files.items():
        archive.writestr(zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0)), data, zipfile.ZIP_DEFLATED)
target = ROOT / f"dist/DlssTextureFix-{VERSION}.zip"
target.parent.mkdir(exist_ok=True)
target.write_bytes(buffer.getvalue())
with zipfile.ZipFile(target) as archive:
    assert archive.testzip() is None and {n: archive.read(n) for n in archive.namelist()} == files
print(f"{target}  {target.stat().st_size} bytes  sha256 {hashlib.sha256(buffer.getvalue()).hexdigest()}")
print(f"DlssTextureFix.dll  sha256 {hashlib.sha256(dll).hexdigest()}")
print("\n".join(f"  {name}  {len(data)}" for name, data in files.items()))
