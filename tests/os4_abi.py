# SPDX-License-Identifier: MPL-2.0
"""Check the native SDK and the actual method table against pcie.sfd."""

import re
from pathlib import Path

root = Path(__file__).resolve().parents[1]


def signature(result, name, args):
    def normalize(text):
        return re.sub(r"\s+", "", text)

    params = [] if args in ("void", "") else args.split(",")
    types = tuple(normalize(re.sub(r"\w+$", "", p.strip())) for p in params)
    return normalize(result), name, types


def sfd_methods():
    for line in (root / "sfd/pcie.sfd").read_text().splitlines():
        if line.startswith(("==", "*")) or "..." in line or not line:
            continue
        decl = re.fullmatch(r"(.+?)(\w+)\((.+)\) \(.*\)", line)
        yield signature(*decl.groups())


def interface_methods():
    header = (root / "include/interfaces/pcie.h").read_text()
    for result, name, args in re.findall(
        r"^    (.+?) APICALL \(\*(\w+)\)\(struct PCIEIFace\* Self(.*?)\);",
        header.replace(",\n        ", ", "), re.MULTILINE
    ):
        if name not in ("Obtain", "Release", "Expunge", "Clone"):
            yield signature(result, name, args.removeprefix(", "))


expected = list(sfd_methods())
assert len(expected) == 59
assert list(interface_methods()) == expected

# Each SFD vector must have a matching native implementation signature.
source = (root / "src/main.c").read_text()
table = source.split("const APTR pciMethods[] = {", 1)[1].split("#endif", 1)[1].split("};", 1)[0]
entries = re.findall(r"\(APTR\)(\w+)", table)
assert len(entries) == len(expected)
for (result, name, args), entry in zip(expected, entries):
    decl = re.search(r"^static (.+?) " + entry + r"\(PCI_SELF([^{}]*)\)\n\{", source, re.MULTILINE)
    assert decl, entry
    params = re.sub(r' PCI_REG\("[ad][0-6]"\)', "", decl[2]).strip(", ")
    assert signature(decl[1], name, params) == (result, name, args), name

print("PCI main interface and SFD agree on all 59 slots")
