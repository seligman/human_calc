#!/usr/bin/env python3
"""Run lines through the Python engine and the C library side by side, and show differences.

    HC_LIB=build/libhuman_calc.so python3 tools/hc_diff.py -e "5 km in mi" -e "sum"
    printf 'x = 5\\nx * 2\\n' | python3 tools/hc_diff.py

Both engines are set up like the test runner: the clock fixed at 2021-07-01 12:34:56 with UTC
5 hours ahead, and test_currency.json (or --rates FILE). Each line goes to the live engines and
to engines restored from each one's saved state before the line, so state problems show too.
A line of "!reset" starts fresh engines; "!rates FILE" starts fresh engines with another rates
file (relative to the c/ directory unless absolute), and a bare "!rates" goes back to --rates.
Lines starting with "##" are comments (a title for the sequence that follows), and empty lines
are skipped, so a regression corpus (tests/corpus/regress.txt) can be read from stdin. Lines
whose results differ are marked "DIFF"; the exit status is 1 if any line differed.
"""
import argparse, json, os, signal, sys
from datetime import datetime

if sys.version_info[:2] != (3, 12):
    print(f"warning: the reference Python is 3.12; on {sys.version.split()[0]} the Python engine's "
          "Unicode data is newer than the C engine's tables, so some differences are expected",
          file=sys.stderr)

C_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROOT_DIR = os.path.dirname(C_DIR)
sys.path.insert(0, ROOT_DIR)
sys.path.insert(0, os.path.join(C_DIR, "python"))

from calc import Calc as PyCalc
import hc_ctypes


def run_one(engine, line):
    try:
        result = engine.calc(line)
        return "<None>" if result is None else result.list_to_string().replace("\n", "|")
    except Exception as e:
        return f"<RAISED:{type(e).__name__}>"


class Pair:
    def __init__(self, rates):
        self.rates = rates
        self.py = self.new(PyCalc)
        self.c = self.new(hc_ctypes.Calc)

    def new(self, cls, state=None):
        return cls(currency_override=self.rates, date_override=datetime(2021, 7, 1, 12, 34, 56),
            utc_zone_offset=5, unserialize=state)

    def line(self, text):
        py_restored = self.new(PyCalc, self.py.serialize())
        c_restored = self.new(hc_ctypes.Calc, self.c.serialize())
        out = {"input": text}
        signal.alarm(5)
        try:
            out["python"] = run_one(self.py, text)
            out["python_restored"] = run_one(py_restored, text)
        except TimeoutError:
            out["python"] = out["python_restored"] = "<TIMEOUT>"
        finally:
            signal.alarm(0)
        out["c"] = run_one(self.c, text)
        out["c_restored"] = run_one(c_restored, text)
        c_restored.close()
        out["diff"] = out["python"] != out["c"] or out["c"] != out["c_restored"] or out["python"] == "<TIMEOUT>"
        return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-e", action="append", default=[], metavar="LINE", help="a line to run (repeatable)")
    ap.add_argument("--rates", default=os.path.join(ROOT_DIR, "test_currency.json"), help="rates file")
    ap.add_argument("--json", action="store_true", help="one JSON object per line")
    ap.add_argument("--only-diff", action="store_true", help="print only lines that differ")
    args = ap.parse_args()

    def alarm(*_):
        raise TimeoutError()
    signal.signal(signal.SIGALRM, alarm)

    lines = args.e or [x.rstrip("\n") for x in sys.stdin]
    pair = Pair(args.rates)
    differed = False
    title = None
    for text in lines:
        if not args.e and (text.startswith("##") or text == ""):
            title = text[2:].strip() or title
            continue
        if text.strip() == "!reset" or text.startswith("!rates"):
            rates = args.rates
            if text.startswith("!rates") and text[6:].strip():
                rates = os.path.join(C_DIR, text[6:].strip())
            pair = Pair(rates)
            if not args.json and not args.only_diff:
                print(f"---- fresh engines ({os.path.relpath(rates, C_DIR)})")
            continue
        out = pair.line(text)
        differed |= out["diff"]
        if args.only_diff and not out["diff"]:
            continue
        if title is not None:
            if args.json:
                out["title"] = title
            else:
                print(f"## {title}")
            title = None
        if args.json:
            print(json.dumps(out, ensure_ascii=False))
        else:
            mark = "DIFF" if out["diff"] else "    "
            print(f"{mark} {text!r:40} py: {out['python']}")
            if out["diff"]:
                print(f"     {'':40} c:  {out['c']}" + (f"   (c restored: {out['c_restored']})" if out["c"] != out["c_restored"] else ""))
    return 1 if differed else 0


if __name__ == "__main__":
    sys.exit(main())
