"""Turn the module+offset lines of a GrayHorizon crash report into function names.

usage: python mapaddr.py <xinput1_3.map> <gh*vr.log | offset ...>
  python mapaddr.py <home>/FH6VR/vr/xinput1_3.map "C:/Program Files (x86)/Steam/steamapps/common/ForzaHorizon6/gh6vr.log"
  python mapaddr.py <home>/FH4VR/dll/xinput1_3.map 0x3e117

The .map must come from the exact build that crashed: build.bat writes it next to the DLL, and make_update.py keeps
each released one in <home>/GrayHorizon/symbols/FH<n>-<version>-<dll sha256 prefix>.map (the version is in
the log's CRASH line, e.g. "gh6vr 1.0.5").
With a log, every "CRASH:" line naming xinput1_3.dll / xinput1_4.dll gets the function appended.
"""
import bisect
import re
import sys


def load_map(path):
    base = 0x180000000
    syms = []
    for line in open(path, encoding="latin-1"):
        m = re.search(r"Preferred load address is ([0-9a-fA-F]+)", line)
        if m:
            base = int(m.group(1), 16)
            continue
        # " 0001:00000aa0       ?Name@@...   0000000180001aa0 f   obj"
        m = re.match(r"\s*[0-9a-fA-F]{4}:[0-9a-fA-F]{8}\s+(\S+)\s+([0-9a-fA-F]{16})\s+(f\s+)?", line)
        if m and m.group(3):
            syms.append((int(m.group(2), 16) - base, m.group(1)))
    syms.sort()
    return syms


def name_of(syms, off):
    i = bisect.bisect_right([s[0] for s in syms], off) - 1
    if i < 0:
        return "?"
    rva, name = syms[i]
    return "%s+0x%X" % (name, off - rva)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    syms = load_map(sys.argv[1])
    args = sys.argv[2:]
    if all(re.fullmatch(r"(0x)?[0-9a-fA-F]+", a) for a in args):
        for a in args:
            print("+%s  %s" % (a, name_of(syms, int(a, 16))))
        return 0
    pat = re.compile(r"(?i:xinput1_[34]\.dll)\+0x([0-9A-Fa-f]+)|(?<=\s)\+0x([0-9A-Fa-f]+)")
    for line in open(args[0], encoding="latin-1"):
        line = line.rstrip("\n")
        if "CRASH:" in line:
            hits = [m.group(1) or m.group(2) for m in pat.finditer(line)]
            if hits:
                line += "   <- " + ", ".join(name_of(syms, int(h, 16)) for h in hits)
        if "CRASH:" in line or "crash log:" in line:
            print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
