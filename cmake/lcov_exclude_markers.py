#!/usr/bin/env python3
"""Apply the LCOV_EXCL_* source markers to an lcov tracefile.

gcovr and lcov drop the lines marked LCOV_EXCL_LINE, and those between
LCOV_EXCL_START and LCOV_EXCL_STOP, while they build a report. llvm-cov does
not read the sources for markers, so its lcov export still reports them.

The branch records of a line that holds JLOG( are dropped as well. The macro
expands to an `if` on whether the stream is active, which is a property of
the test run and not of the code: without them the line counts as covered
when it ran, instead of as partially covered.

    lcov_exclude_markers.py coverage.lcov.raw > coverage.lcov
"""

import sys


def excluded_lines(path):
    """The line numbers of `path` that the markers exclude, and those of
    its JLOG( lines."""
    excluded, logs = set(), set()
    try:
        with open(path, errors="replace") as source:
            in_region = False
            for number, text in enumerate(source, 1):
                if "LCOV_EXCL_START" in text:
                    in_region = True
                if in_region or "LCOV_EXCL_LINE" in text:
                    excluded.add(number)
                if "LCOV_EXCL_STOP" in text:
                    in_region = False
                if "JLOG(" in text:
                    logs.add(number)
    except OSError:
        pass  # not a file we can read (generated, external): nothing to apply
    return excluded, logs


def filter_record(record, excluded, logs):
    """One SF..end_of_record block without its excluded lines, and without
    the branches of its `logs` lines.

    The LF/LH/BRF/BRH/FNF/FNH totals stay as llvm-cov wrote them. It counts
    them its own way (a template once, not once per instantiation), so the
    records do not add up to them to begin with, and Codecov ignores them.
    """

    def field(line):
        # "DA:12,3" -> ("DA", "12", "3"); the function name of FN/FNDA may
        # itself hold ':' or ',', so both splits stop at the first one.
        key, _, value = line.partition(":")
        first, _, rest = value.partition(",")
        return key, first, rest

    dropped_functions = {
        rest
        for key, first, rest in map(field, record)
        if key == "FN" and int(first) in excluded
    }

    def keep(line):
        key, first, rest = field(line)
        if key == "DA":
            return int(first) not in excluded
        if key == "BRDA":
            return int(first) not in excluded and int(first) not in logs
        if key in ("FN", "FNDA"):
            return rest not in dropped_functions
        return True

    return [line for line in record if keep(line)]


def main(tracefile, out):
    record = []
    with open(tracefile) as lines:
        for line in lines:
            record.append(line.rstrip("\n"))
            if record[-1] != "end_of_record":
                continue
            excluded, logs = excluded_lines(record[0].partition(":")[2])
            if excluded or logs:
                record = filter_record(record, excluded, logs)
            out.write("\n".join(record) + "\n")
            record = []


def self_test():
    import io
    import os
    import tempfile

    with tempfile.TemporaryDirectory() as tmp:
        source = os.path.join(tmp, "a.cpp")
        with open(source, "w") as f:
            f.write(
                "int kept() {\n"  # 1
                "    return 1;  // LCOV_EXCL_LINE\n"  # 2
                "}\n"  # 3
                "// LCOV_EXCL_START\n"  # 4
                "int dropped() {\n"  # 5
                "    return 2;\n"  # 6
                "}\n"  # 7
                "// LCOV_EXCL_STOP\n"  # 8
                "int after() { return 3; }\n"  # 9
            )
        logging = os.path.join(tmp, "b.cpp")
        with open(logging, "w") as f:
            f.write(
                "void f(bool x) {\n"  # 1
                "    JLOG(j.info()) << x;\n"  # 2
                "    if (x) g();\n"  # 3
                "}\n"  # 4
            )
        tracefile = os.path.join(tmp, "in.lcov")
        with open(tracefile, "w") as f:
            f.write(
                f"SF:{source}\nFN:1,kept\nFN:5,dropped\nFN:9,after\n"
                "FNDA:1,kept\nFNDA:0,dropped\nFNDA:0,after\nFNF:3\nFNH:1\n"
                "DA:1,1\nDA:2,0\nDA:3,1\nDA:5,0\nDA:6,0\nDA:9,0\n"
                "BRDA:2,0,0,0\nBRDA:6,0,0,-\nBRDA:9,0,0,1\nBRDA:9,0,1,0\n"
                "BRF:4\nBRH:1\nLF:6\nLH:2\nend_of_record\n"
                f"SF:{logging}\nDA:2,1\nDA:3,1\n"
                "BRDA:2,0,0,1\nBRDA:2,0,1,0\nBRDA:3,0,0,1\nBRDA:3,0,1,0\n"
                "end_of_record\n"
                "SF:/nonexistent\nDA:1,0\nLF:1\nLH:0\nend_of_record\n"
            )
        out = io.StringIO()
        main(tracefile, out)
        assert out.getvalue() == (
            f"SF:{source}\nFN:1,kept\nFN:9,after\n"
            "FNDA:1,kept\nFNDA:0,after\nFNF:3\nFNH:1\n"
            "DA:1,1\nDA:3,1\nDA:9,0\n"
            "BRDA:9,0,0,1\nBRDA:9,0,1,0\n"
            "BRF:4\nBRH:1\nLF:6\nLH:2\nend_of_record\n"
            f"SF:{logging}\nDA:2,1\nDA:3,1\n"
            "BRDA:3,0,0,1\nBRDA:3,0,1,0\n"
            "end_of_record\n"
            "SF:/nonexistent\nDA:1,0\nLF:1\nLH:0\nend_of_record\n"
        ), out.getvalue()


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test()
    elif len(sys.argv) == 2:
        main(sys.argv[1], sys.stdout)
    else:
        sys.exit(__doc__)
