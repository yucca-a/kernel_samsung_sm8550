#!/usr/bin/env python3
"""Check a module's versioned imports against actual provider exports.

Pass the exact provider ELFs from the target image (including early vendor_boot
modules), replacing superseded providers with their candidate ELFs. An incomplete
provider set produces a partial report and a failing exit status.
"""
import argparse
import csv
import subprocess
import sys
from pathlib import Path


def module_symbols(path, option):
    if option == "--show-exports":
        # kmod returns ENODATA for a valid module without exported symbols.
        from elftools.elf.elffile import ELFFile
        with path.open("rb") as source:
            elf = ELFFile(source)
            if elf.header.e_type != "ET_REL" or elf.get_section_by_name(".modinfo") is None:
                raise ValueError(f"{path}: expected a kernel module")
            if not any(section.name.startswith("__ksymtab") and section.name != "__ksymtab_strings"
                       for section in elf.iter_sections()):
                return
    output = subprocess.check_output(["modprobe", option, str(path.resolve())], text=True)
    for line in output.splitlines():
        crc, symbol = line.split()
        yield symbol, int(crc, 16)


def compare(consumer, providers, kernel_symvers, stream):
    exports = {}

    def add(symbol, owner, crc):
        if symbol in exports:
            raise ValueError(f"duplicate provider for {symbol}: {exports[symbol][0]} and {owner}")
        exports[symbol] = (owner, crc)

    if kernel_symvers:
        for line in kernel_symvers.read_text().splitlines():
            crc, symbol, owner, *_ = line.split()
            if owner == "vmlinux":
                add(symbol, owner, int(crc, 16))
    for module in providers:
        for symbol, crc in module_symbols(module, "--show-exports"):
            add(symbol, module.name, crc)

    imports = sorted(module_symbols(consumer, "--show-modversions"))
    if not imports:
        raise ValueError(f"{consumer}: empty module version table")
    writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
    writer.writerow(("symbol", "required_crc", "provider", "export_crc", "status"))
    valid = True
    for symbol, required in imports:
        provider, actual = exports.get(symbol, ("", None))
        status = "missing" if actual is None else "match" if required == actual else "mismatch"
        valid &= status == "match"
        writer.writerow((symbol, f"0x{required:08x}", provider,
                         "" if actual is None else f"0x{actual:08x}", status))
    return valid


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("consumer", type=Path)
    parser.add_argument("--provider", type=Path, nargs="+", required=True)
    parser.add_argument("--kernel-symvers", type=Path)
    args = parser.parse_args()
    return 0 if compare(args.consumer, args.provider, args.kernel_symvers, sys.stdout) else 1


if __name__ == "__main__":
    sys.exit(main())
