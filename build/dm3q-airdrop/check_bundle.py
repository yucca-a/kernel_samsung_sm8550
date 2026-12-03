"""Audit imports using the running build and the unchanged vendor providers."""
import csv
import subprocess
import sys
from pathlib import Path

package, kernel, retained = map(Path, sys.argv[1:])
exports = {}
def add(symbol, crc, owner):
    if symbol in exports:
        raise ValueError(f"duplicate provider for {symbol}")
    exports[symbol] = (crc.lower(), owner)

for source in (kernel, retained):
    for line in source.read_text().splitlines():
        crc, symbol, module, *_ = line.split()
        if source == retained or module == "vmlinux":
            add(symbol, crc, module)

with (package / "imports.tsv").open("w") as stream:
    writer = csv.writer(stream, delimiter="\t", lineterminator="\n")
    writer.writerow(("consumer", "symbol", "crc", "provider"))
    for name in ("cnss2", "kiwi_v2", "wonder"):
        module = str((package / f"{name}.ko").resolve())
        imports = subprocess.check_output(["modprobe", "--show-modversions", module], text=True).splitlines()
        if not imports:
            raise ValueError(f"no versioned imports in {name}")
        for line in imports:
            crc, symbol = line.split()
            actual, provider = exports.get(symbol, (None, None))
            if actual != crc.lower():
                raise ValueError(f"{name}: {symbol} needs {crc}, got {actual} from {provider}")
            writer.writerow((name, symbol, crc, provider))
        if name != "wonder":
            for line in subprocess.check_output(["modprobe", "--show-exports", module], text=True).splitlines():
                crc, symbol = line.split()
                add(symbol, crc, name)
