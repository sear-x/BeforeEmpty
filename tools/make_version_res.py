"""Writes src/version.res: a VERSIONINFO resource (no resource compiler needed; the linker takes .res files directly).
Gives Windows a display name for BeforeEmpty (notifications, Task Manager, Startup apps, file properties).
Usage: python tools/make_version_res.py 1.1.0
"""
import os, struct, sys

def pad4(b):
    return b + b"\0" * (-len(b) % 4)

def node(key, value=b"", children=(), text=False):
    # VS_VERSIONINFO / StringFileInfo / StringTable / String / VarFileInfo / Var:
    # wLength, wValueLength, wType, szKey, padding, Value, padding, Children. wLength excludes trailing padding.
    out = pad4(struct.pack("<HHH", 0, 0, 0) + (key + "\0").encode("utf-16-le")) + value
    for c in children:
        out = pad4(out) + c
    vlen = len(value) // 2 if text else len(value)   # text values are counted in WCHARs
    return struct.pack("<HHH", len(out), vlen, 1 if text else 0) + out[6:]

def string(key, val):
    return node(key, (val + "\0").encode("utf-16-le"), text=True)

def main():
    ver = sys.argv[1] if len(sys.argv) > 1 else "1.1.0"
    a, b, c = (int(x) for x in ver.split("."))
    ffi = struct.pack("<13I", 0xFEEF04BD, 0x00010000, (a << 16) | b, (c << 16), (a << 16) | b, (c << 16), 0x3F, 0, 0x40004, 1, 0, 0, 0)
    strings = [string(k, v) for k, v in [
        ("FileDescription", "BeforeEmpty"),
        ("FileVersion", ver),
        ("InternalName", "BeforeEmpty"),
        ("LegalCopyright", "MIT License"),
        ("OriginalFilename", "BeforeEmpty.exe"),
        ("ProductName", "BeforeEmpty"),
        ("ProductVersion", ver),
    ]]
    table = node("040904b0", children=strings)
    sfi = node("StringFileInfo", children=[table])
    var = node("Translation", struct.pack("<HH", 0x0409, 1200))
    vfi = node("VarFileInfo", children=[var])
    data = node("VS_VERSION_INFO", ffi, children=[sfi, vfi])
    # .res file: an empty leading entry, then RT_VERSION (16) / ID 1 / en-US
    def res_entry(rtype, rname, lang, payload):
        hdr = struct.pack("<HHHH", 0xFFFF, rtype, 0xFFFF, rname) + struct.pack("<IHHII", 0, 0x30, lang, 0, 0)
        return pad4(struct.pack("<II", len(payload), 8 + len(hdr)) + hdr + payload)
    empty = struct.pack("<II", 0, 32) + struct.pack("<HHHH", 0xFFFF, 0, 0xFFFF, 0) + struct.pack("<IHHII", 0, 0, 0, 0, 0)
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "version.res")
    with open(out, "wb") as f:
        f.write(empty + res_entry(16, 1, 0x0409, data))
    print("wrote", os.path.normpath(out), len(data), "bytes of VERSIONINFO for", ver)

if __name__ == "__main__":
    main()
