"""Print named functions and struct types out of a C file, so a host test runs the real code.

extract.py <file.c> <name>...
"""
import re
import sys

source = open(sys.argv[1]).read()
for name in sys.argv[2:]:
    if name.endswith("_t"):
        pattern = r"^typedef [^\n]*\{\n(?:[^}\n][^\n]*\n|\n)*\} " + name + r";\n"
    else:
        pattern = (r"^(?![\s/])[^\n;{]*\b" + name +
                   r"\([^;{]*\) \{\n.*?^\}\n")
    match = re.search(pattern, source, re.M | re.S)
    if not match:
        sys.exit(f"{sys.argv[1]}: no {name}")
    print(match.group(0))
