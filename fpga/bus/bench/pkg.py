"""bus_pkg.sv's and can_pkg.sv's numbers for the bench: every localparam and enum member that is an integer expression,
read from the packages themselves on each run (nothing copied by hand)."""
import os, re

RTL = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'rtl')
PKG = os.path.join(RTL, 'bus_pkg.sv')
CAN_PKG = os.path.join(RTL, 'can_pkg.sv')

def _expr(s):
    s = re.sub(r"\b\d*'[sS]?[hH]([0-9a-fA-F_]+)", lambda m: str(int(m.group(1).replace('_', ''), 16)), s)
    s = re.sub(r"\b\d*'[sS]?[dD]([0-9_]+)", lambda m: m.group(1).replace('_', ''), s)
    s = re.sub(r"\b\d*'[sS]?[bB]([01_]+)", lambda m: str(int(m.group(1).replace('_', ''), 2)), s)
    s = re.sub(r"\b(\d+|[A-Z][A-Z0-9_]*)'\(", '(', s)          # size casts: 16'(x), W'(x)
    s = re.sub(r"\b[a-z_]+_pkg::", '', s)                     # another package's name: the bench has them all
    return s.replace('/', '//')

def load(path=PKG, k=None):
    text = re.sub(r'//[^\n]*', '', open(path).read())
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    k = dict(k or {})
    stmts = re.findall(r'localparam\b([^;]*);', text) + re.findall(r'typedef\s+enum[^{]*\{([^}]*)\}', text)
    for st in stmts:
        for name, val in re.findall(r'\b([A-Z][A-Z0-9_]*)\s*=\s*([^,]+)', st):
            try: k[name] = int(eval(_expr(val), {}, dict(k)))
            except Exception: pass                                # a non-integer (struct type etc.): not needed
    return k

K = load(CAN_PKG, load())
