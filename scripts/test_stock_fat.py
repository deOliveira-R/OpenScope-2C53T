#!/usr/bin/env python3
"""Mutation check for firmware/tests/test_stock_fat.c.

Each mutation removes one guard of util/stock_fat.c or of the region layer's
claim (flash_regions.c) in a scratch copy, and the C suite must go red. A test
that has never been seen to fail is not evidence (same reason as
scripts/test_flash_regions.py).

  python3 -I scripts/test_stock_fat.py
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

FW = Path(__file__).resolve().parent.parent / "firmware"
FILES = ["src/util/stock_fat.c", "src/util/stock_fat.h", "src/drivers/flash_regions.c",
         "src/drivers/flash_regions.h", "tests/test_stock_fat.c"]
SF, FR = "src/util/stock_fat.c", "src/drivers/flash_regions.c"

# (name, file, old, new): old must appear exactly once
MUTATIONS = [
    ("FAT12 nibble of an odd entry", SF,
     "uint8_t hi = in_claim(e1, first, last) ? (uint8_t)(v & 0x0Fu)",
     "uint8_t hi = in_claim(e1, first, last) ? (uint8_t)((v >> 4) & 0x0Fu)"),
    ("FAT1 never rebuilt after a cut", SF,
     "    if (v.two_span_ok && v.one_from_two) {", "    if (0) {"),
    ("FAT2 rebuilt first", SF,
     "        st = rebuild(0u, 1u);\n        if (st != STOCK_FAT_CLAIMED) return st;\n    }\n    st = rebuild(1u, 0u);",
     "        st = rebuild(1u, 0u);\n        if (st != STOCK_FAT_CLAIMED) return st;\n    }\n    st = rebuild(0u, 1u);"),
    ("claimed regions writable before the confirm", FR,
     "(r->kind == FLASH_REGION_KIND_CLAIMED && g_claimed)", "(r->kind == FLASH_REGION_KIND_CLAIMED)"),
    ("no blank check", SF,
     "        st = check_blank(detail, &stubs);\n        if (st != STOCK_FAT_FREE) return st;", "        (void)check_blank;"),
    ("FAT2 finished without FAT1 complete", SF,
     "if (v.one_marked && v.two_from_one) {", "if (v.two_from_one) {"),
    ("finished sectors redone", SF, "        if (same) continue;", "        (void)same;"),
    ("stock file in the span ignored", SF, "        if (!v.two_span_ok) {", "        if (0) {"),
    ("stock-FAT path open to any region", FR,
     "return (r != NULL && r->kind == FLASH_REGION_KIND_STOCK_FAT) ? r : NULL;", "return r;"),
    ("init keeps the claim", FR, "    g_claimed = false;\n    g_backend = NULL;", "    g_backend = NULL;"),
    ("claimed when only FAT1 is marked", SF,
     "if (v.equal && v.one_marked) return log->last_done", "if (v.one_marked) return log->last_done"),
    ("differing copies finished without our journal", SF,
     "    if (log->last < 0 || log->last_done) return STOCK_FAT_INCONSISTENT;", "    (void)0;"),
    ("a DONE record taken for a journal", SF,
     "    if (log->last < 0 || log->last_done) return STOCK_FAT_INCONSISTENT;",
     "    if (log->last < 0) return STOCK_FAT_INCONSISTENT;"),
    ("unlocked without a DONE record", SF,
     "return log->last_done ? STOCK_FAT_CLAIMED : STOCK_FAT_UNRECORDED;", "return STOCK_FAT_CLAIMED;"),
    ("an open record counted as ownership", SF, "log->owned |= log->last_done;", "log->owned = true;"),
    ("blank check skipped for any record", SF,
     "    if (!log.owned) {\n        st = check_blank", "    if (log.last < 0) {\n        st = check_blank"),
    ("record compared without version and span", SF,
     "memcmp(p, w, SFAT_RECORD_STATE * sizeof want[0])", "memcmp(p, w, 4u * sizeof want[0])"),
    ("DONE before the marks are verified", SF,
     "        if (log_open(&log, !log.owned) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;\n    }",
     "        if (log_open(&log, !log.owned) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;\n    }\n    (void)log_close(&log);"),
    ("a cut record not written again in its slot", SF,
     "takes = has_bits_of(p[i], w[i]);", "takes = p[i] == SFAT_ERASED;"),
    ("a log with a DONE record erased while unmarked", SF,
     "log_open(&log, !log.owned)", "log_open(&log, true)"),
    ("a missing record written into the last free slot", SF,
     "    } else if (log->last < 0 && log->next2 >= 0) {", "    } else if (log->last < 0 && log->next >= 0) {"),
    ("a claim closed with no slot left after it", SF,
     "    if (log->last >= 0 && log->next >= 0) {", "    if (log->last >= 0) {"),
    ("empty-directory rule ignores the self cluster", SF,
     "                rd16(dot + SFAT_DIRENT_CLUSTER) != cluster) {", "                0) {"),
]


def build_and_run(root: Path) -> int:
    exe = root / "t"
    cc = subprocess.run(["cc", "-std=gnu11", "-O2", "-w", "-Isrc/util", "-Isrc/drivers",
                         "tests/test_stock_fat.c", "src/util/stock_fat.c", "src/drivers/flash_regions.c",
                         "-o", str(exe)], cwd=root, capture_output=True, text=True)
    if cc.returncode != 0:
        print(cc.stderr)
        return -1
    return subprocess.run([str(exe)], cwd=root, capture_output=True, text=True).returncode


def main() -> int:
    survivors = []
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for f in FILES:
            (root / f).parent.mkdir(parents=True, exist_ok=True)
        def fresh():
            for f in FILES:
                shutil.copy(FW / f, root / f)
        fresh()
        if build_and_run(root) != 0:
            print("the unmutated suite fails")
            return 1
        for name, f, old, new in MUTATIONS:
            fresh()
            text = (root / f).read_text()
            if text.count(old) != 1:
                print(f"STALE  {name}: target appears {text.count(old)} times in {f}")
                survivors.append(name)
                continue
            (root / f).write_text(text.replace(old, new))
            rc = build_and_run(root)
            print(("caught " if rc > 0 else "MISSED ") + name)
            if rc <= 0:
                survivors.append(name)
    print(f"{len(MUTATIONS) - len(survivors)}/{len(MUTATIONS)} mutations caught")
    return 1 if survivors else 0


if __name__ == "__main__":
    sys.exit(main())
