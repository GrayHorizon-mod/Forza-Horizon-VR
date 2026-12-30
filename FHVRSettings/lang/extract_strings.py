"""extract_strings.py - the English strings GrayHorizon translates, and the language files kept in step with them.

    python extract_strings.py            list: strings-en.txt (every string, where it is used)
    python extract_strings.py --merge    also rewrite de/fr/es/ja/zh/ru.txt in that order: translations kept, a new string
                                         gets an empty "= " line (shown in English until it is filled in), a string no
                                         longer in the code goes to the end under "# --- no longer used"
    python extract_strings.py --lint     the wide strings in the Settings sources that look like words and are not marked
                                         (Tr / Tf / N_ or a call that translates): candidates that were missed
    python extract_strings.py --check    per language: how many strings are filled in, and lines whose % formats differ

Where strings are found (see ghlang.h for how the code marks them):
  mods (xrhook.cpp, camhook.cpp, ghmenu.inc, ghshot.inc ... in each mod folder): GhTr( GhFmt( N_( XrToast( XrToastFor( PerfTr( PerfF( PerfS(,
      the menu tables {"Label", MI_...}, the HUD element ids in kPanelDefs, s.verdict = ..., names[] = {...}
  Settings (FHVRSettings and FH3VR\\settings: fhvr_settings.cpp, ghreset.inc, ghupdate.cpp): Tr( Tf( N_( GhTrW( GhFmtW(
      Status( lab( Label( note( picNote( Combo( and Mk(L"BUTTON" / L"STATIC", L"...")
"""
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
LANGS = ["de", "fr", "es", "ja", "zh", "ru"]
NAMES = {"de": "Deutsch", "fr": "Français", "es": "Español", "ja": "日本語", "zh": "简体中文", "ru": "Русский"}

MODS = [("FH6", r"FH6VR\vr"), ("FH5", r"FH5VR\vr"), ("FH4", r"FH4VR\dll"), ("FH3", r"FH3VR\dll")]
MOD_FILES = ["ghphoto.inc", "ghphotodraw.inc", "ghmenudraw.inc", "ghmenu.inc", "camhook.cpp", "xrhook.cpp", "ghshot.inc", "ghwarp.inc", "ghcarexpo.inc", "ghjoy.inc", "ghreshade.inc", "ghsmooth.inc", "dxhook.cpp"]
SETTINGS = [("Settings", r"FHVRSettings", ["fhvr_settings.cpp", "ghreset.inc", "ghupdate.cpp", "ghsupport.inc"]),
            ("FH3 Settings", r"FH3VR\settings", ["fhvr_settings.cpp", "ghupdate.cpp"])]


# ---------- C source reading
def strip_comments(src):
    """comments blanked out (strings kept), so a call inside a comment is not taken"""
    out, i, n = [], 0, len(src)
    while i < n:
        c = src[i]
        if c == '"' or (c == "'" ):
            q = c
            j = i + 1
            while j < n and src[j] != q:
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1])
            i = j + 1
        elif src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def unescape_c(body, wide):
    """the run-time text of a C literal's body"""
    out, i = [], 0
    raw = bytearray()

    def flush():
        if raw:
            out.append(raw.decode("utf-8", "replace"))
            raw.clear()
    while i < len(body):
        c = body[i]
        if c == "\\" and i + 1 < len(body):
            d = body[i + 1]
            if d in "uU":   # \uXXXX / \UXXXXXXXX (the text the program shows: "open\u2014otherwise" is an em dash)
                n = 4 if d == "u" else 8
                flush()
                out.append(chr(int(body[i + 2:i + 2 + n], 16)))
                i += 2 + n
                continue
            if d == "x":
                m = re.match(r"[0-9a-fA-F]+", body[i + 2:])
                v = int(m.group(0), 16)
                if wide:
                    flush()
                    out.append(chr(v))
                else:
                    raw.append(v & 0xFF)
                i += 2 + len(m.group(0))
                continue
            flush()
            out.append({"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'", "0": "\0"}.get(d, d))
            i += 2
            continue
        flush()
        out.append(c)
        i += 1
    flush()
    return "".join(out)


LIT = re.compile(r'(L?)"((?:[^"\\\n]|\\.)*)"')


def literals(expr):
    """the strings in an expression, adjacent literals joined (as the compiler does)"""
    res, last_end, cur = [], None, None
    for m in LIT.finditer(expr):
        text = unescape_c(m.group(2), m.group(1) == "L")
        if cur is not None and expr[last_end:m.start()].strip() == "":
            cur += text
        else:
            if cur is not None:
                res.append(cur)
            cur = text
        last_end = m.end()
    if cur is not None:
        res.append(cur)
    return res


def call_args(src, start):
    """src[start] is '(' : the text up to its matching ')' (strings skipped)"""
    depth, i, n = 0, start, len(src)
    while i < n:
        c = src[i]
        if c == '"':
            j = i + 1
            while j < n and src[j] != '"':
                j += 2 if src[j] == "\\" else 1
            i = j + 1
            continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return src[start + 1:i]
        i += 1
    return src[start + 1:]


def first_arg(args):
    depth, i = 0, 0
    while i < len(args):
        c = args[i]
        if c == '"':
            j = i + 1
            while j < len(args) and args[j] != '"':
                j += 2 if args[j] == "\\" else 1
            i = j + 1
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "," and depth == 0:
            return args[:i]
        i += 1
    return args


def split_args(args):
    out = []
    while args:
        a = first_arg(args)
        out.append(a)
        args = args[len(a) + 1:]
    return out


def wordy(s):
    return re.search(r"[A-Za-z]{2}", s) is not None


# ---------- finding the strings
def find_calls(src, names):
    for m in re.finditer(r"\b(" + "|".join(map(re.escape, names)) + r")\s*\(", src):
        yield m.group(1), call_args(src, m.end() - 1), src.count("\n", 0, m.start()) + 1


def from_mod(path):
    src = strip_comments(open(path, encoding="utf-8", errors="replace").read())
    found = []
    for name, args, line in find_calls(src, ["GhTr", "N_", "para", "PerfTr"]):   # (PerfTr: the performance summary, 2026-12-17)   # (para: the welcome / summary pages' paragraphs, GhTr inside)
        found += [(s, line) for s in literals(args)]
    # formatting calls: the format argument only (word arguments are wrapped in GhTr and found above)
    for name, args, line in find_calls(src, ["GhFmt", "XrToast", "XrToastFor", "PerfF", "PerfS"]):
        parts = split_args(args)
        if name == "PerfF":   # PerfF(file, fmt, ...)
            parts = parts[1:]
        elif name == "PerfS":   # PerfS(buf, size, fmt, ...)
            parts = parts[2:]
        elif name == "GhFmt":   # GhFmt(buf, fmt, ...) or GhFmt(buf, size, fmt, ...)
            parts = parts[1:]
            if parts and '"' not in parts[0]:
                parts = parts[1:]
        elif name == "XrToastFor":
            parts = parts[1:]
        if parts:
            found += [(s, line) for s in literals(parts[0])]
    for m in re.finditer(r'\{\s*"((?:[^"\\]|\\.)*)"\s*,\s*MI_', src):   # menu rows
        found.append((unescape_c(m.group(1), False), src.count("\n", 0, m.start()) + 1))
    m = re.search(r"const PanelDef kPanelDefs\[kPanels\] = \{(.*?)\n\};", src, re.S)   # HUD element ids (menu shows them)
    if m:
        for p in re.finditer(r'\{\s*"([a-z_]+)"\s*,\s*(?:true|false)', m.group(1)):
            found.append((p.group(1), src.count("\n", 0, m.start() + p.start()) + 1))
    for m in re.finditer(r"\bs\.verdict\s*=([^;]*);", src):   # the performance verdicts
        found += [(s, src.count("\n", 0, m.start()) + 1) for s in literals(m.group(1))]
    for m in re.finditer(r"names\[\]\s*=\s*\{([^}]*)\}", src):
        found += [(s, src.count("\n", 0, m.start()) + 1) for s in literals(m.group(1))]
    return [(s, l) for s, l in found if wordy(s)]


TRANSLATING_CALLS = ["Tr", "Tf", "N_", "GhTrW", "GhFmtW", "Status"]
FIRST_ARG_CALLS = ["lab", "Label", "note", "picNote"]


def from_settings(path):
    src = strip_comments(open(path, encoding="utf-8", errors="replace").read())
    found = []
    for name, args, line in find_calls(src, ["Tr", "N_", "GhTrW", "Status"]):
        found += [(s, line) for s in literals(args)]
    for name, args, line in find_calls(src, ["Tf", "GhFmtW"]):   # the format only
        found += [(s, line) for s in literals(first_arg(args))]
    for name, args, line in find_calls(src, FIRST_ARG_CALLS):
        found += [(s, line) for s in literals(first_arg(args))]
    for name, args, line in find_calls(src, ["Combo"]):
        b = args.find("{")
        if b >= 0:
            found += [(s, line) for s in literals(args[b:])]
    for name, args, line in find_calls(src, ["Mk"]):
        a = first_arg(args)
        if '"BUTTON"' in a or '"STATIC"' in a:
            rest = args[len(a) + 1:]
            found += [(s, line) for s in literals(first_arg(rest))]
    return [(s, l) for s, l in found if wordy(s)]


def collect():
    """[(group, [(string, [refs])])] in a stable order, each string once (first group that has it)"""
    seen, groups = set(), []

    def add(group, items):
        out = {}
        for s, ref in items:
            if s in seen and s not in out:
                continue
            out.setdefault(s, []).append(ref)
            seen.add(s)
        groups.append((group, list(out.items())))
    for label, folder, files in SETTINGS:
        items = []
        for f in files:
            p = os.path.join(ROOT, folder, f)
            if os.path.exists(p):
                items += [(s, f"{folder}\\{f}:{l}") for s, l in from_settings(p)]
        add(label, items)
    for label, folder in MODS:
        items = []
        for f in MOD_FILES:
            p = os.path.join(ROOT, folder, f)
            if os.path.exists(p):
                items += [(s, f"{folder}\\{f}:{l}") for s, l in from_mod(p)]
        add(f"{label} mod (headset menu and messages)", items)
    return groups


def esc(s):
    return s.replace("\\", "\\\\").replace("\n", "\\n").replace("\t", "\\t")


def unesc(s):
    out, i = [], 0
    while i < len(s):
        if s[i] == "\\" and i + 1 < len(s) and s[i + 1] in "nt\\":
            out.append({"n": "\n", "t": "\t", "\\": "\\"}[s[i + 1]])
            i += 2
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


def read_lang(path):
    """{english: translation} from a language file (the same rules as ghlang.h)"""
    tr, en = {}, None
    if not os.path.exists(path):
        return tr
    for line in open(path, encoding="utf-8-sig").read().splitlines():
        if not line or line.startswith("#"):
            continue
        if line.startswith("="):
            if en is not None:
                tr[en] = unesc(line[2:] if line.startswith("= ") else line[1:])
            en = None
        else:
            en = unesc(line)
    return tr


# the % conversions, as ghlang.h GhFmtSig reads them
def fmt_sig(f):
    sig, numbered, plain, i = [], [], False, 0
    while i < len(f):
        if f[i] != "%":
            i += 1
            continue
        i += 1
        if i >= len(f):
            return None
        if f[i] == "%":
            i += 1
            continue
        m = re.match(r"(\d+)\$", f[i:])
        n = 0
        if m:
            n = int(m.group(1))
            i += len(m.group(0))
        m = re.match(r"[-+#0]*\d*(?:\.\d*)?((?:hh|h|ll|l|L|z|j|t|w|I64|I32|I)*)([diouxXcCeEfFgGaAsSp])", f[i:])
        if not m:
            return None
        t = m.group(1) + ("i" if m.group(2) in "diouxXcC" else "f" if m.group(2) in "eEfFgGaA" else "p" if m.group(2) == "p" else "s")
        i += len(m.group(0))
        if n:
            numbered.append((n, t))
        else:
            plain = True
            sig.append(t)
    if numbered:
        if plain:
            return None
        numbered.sort()
        if [n for n, _ in numbered] != list(range(1, len(numbered) + 1)):
            return None
        sig = [t for _, t in numbered]
    return sig


def fmt_same(en, tr):
    a = fmt_sig(en)
    if a is None:
        return en.count("%") == tr.count("%")
    return fmt_sig(tr) == a


def main():
    groups = collect()
    total = sum(len(g[1]) for g in groups)
    with open(os.path.join(HERE, "strings-en.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write(f"# GrayHorizon: every string that is translated ({total}), written by extract_strings.py - do not edit\n")
        for g, items in groups:
            f.write(f"\n# --- {g} ({len(items)})\n")
            for s, refs in items:
                f.write(f"{esc(s)}\n#   {', '.join(refs[:3])}{' ...' if len(refs) > 3 else ''}\n")
    print(f"{total} strings -> strings-en.txt")

    if "--merge" in sys.argv:
        for l in LANGS:
            p = os.path.join(HERE, f"{l}.txt")
            old = read_lang(p)
            used, filled = set(), 0
            lines = [f"# GrayHorizon - {NAMES[l]} ({l})",
                     "# Each English line is followed by its translation after \"= \". Keep the % codes (%s, %d, %.1f ...) the same,",
                     "# in the same order - or number them (%1$s, %2$d) to change the order. \\n is a line break. Spaces at either end count.",
                     "# An empty \"= \" line shows the English. Written in order by lang\\extract_strings.py --merge (translations are kept)."]
            for g, items in groups:
                lines.append("")
                lines.append(f"# --- {g}")
                for s, refs in items:
                    t = old.get(s, "")
                    used.add(s)
                    filled += bool(t)
                    lines.append(esc(s))
                    lines.append("= " + esc(t))
            gone = [s for s in old if s not in used and old[s]]
            if gone:
                lines.append("")
                lines.append("# --- no longer used (kept in case the string comes back)")
                for s in gone:
                    lines.append(esc(s))
                    lines.append("= " + esc(old[s]))
            with open(p, "w", encoding="utf-8", newline="\n") as f:
                f.write("\n".join(lines) + "\n")
            print(f"  {l}.txt: {filled}/{total} filled in" + (f", {len(gone)} no longer used" if gone else ""))

    if "--check" in sys.argv:
        keys = {s for _, items in groups for s, _ in items}
        for l in LANGS:
            tr = read_lang(os.path.join(HERE, f"{l}.txt"))
            have = sum(1 for k in keys if tr.get(k))
            badf = [k for k, v in tr.items() if v and not fmt_same(k, v)]
            print(f"  {l}: {have}/{len(keys)} filled in, {len(badf)} with a different % format")
            for k in badf:
                print(f"      {esc(k)!r} -> {esc(tr[k])!r}")

    if "--lint" in sys.argv:
        skip_calls = ("UpdLog", "Get(", "GetInt", "WritePrivateProfileString", "put(", "Log(", "RegCreateKey", "RegGetValue",
                      "RegSetValue", "OpenFileMapping", "CreateMutex", "FindWindow", "lstrcmp", "wcscmp", "wcsncmp", "ShellExecute",
                      "GetPrivateProfile", "_wfopen", "CreateFile", "GhWiden", "HsGet", "HsSec", "swscanf", "GetFileAttributes",
                      "LoadLibrary", "GetProcAddress", "SetWindowTheme", "RegisterClass", "CreateWindowExW(0, L\"fhvr", "*err =",
                      "return *err", "err = L", "->err", "r->err", "lpVerb", "args =")
        for label, folder, files in SETTINGS:
            for fn in files:
                p = os.path.join(ROOT, folder, fn)
                if not os.path.exists(p):
                    continue
                src = strip_comments(open(p, encoding="utf-8", errors="replace").read())
                marked = set()
                for name, args, line in find_calls(src, TRANSLATING_CALLS + FIRST_ARG_CALLS + ["Combo", "Mk"]):
                    marked.update(literals(args))
                for no, text in enumerate(src.splitlines(), 1):
                    if any(k in text for k in skip_calls):
                        continue
                    for m in LIT.finditer(text):
                        if m.group(1) != "L":
                            continue
                        s = unescape_c(m.group(2), True)
                        if re.search(r"[A-Za-z]{2,}[ ,.:!?][^\\]*[A-Za-z]", s) and s not in marked and not any(s in x for x in marked):
                            print(f"  {folder}\\{fn}:{no}: {esc(s)[:110]}")


if __name__ == "__main__":
    main()
