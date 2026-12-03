"""Extract ARM64 target vendor symbol versions for the local modpost experiment."""
from io import BytesIO
from pathlib import Path
from elftools.elf.elffile import ELFFile

for path in sorted(Path(".").glob("*.ko")):
    with BytesIO(path.read_bytes()) as stream:
        elf = ELFFile(stream)
        table = elf.get_section_by_name(".symtab")
        for entry in table.iter_symbols():
            if not entry.name.startswith("__ksymtab_"):
                continue
            symbol = entry.name.removeprefix("__ksymtab_")
            section = elf.get_section(entry["st_shndx"]).name
            export = {"__ksymtab": "EXPORT_SYMBOL", "__ksymtab_gpl": "EXPORT_SYMBOL_GPL"}[section]
            crc, = table.get_symbol_by_name("__crc_" + symbol)
            if crc["st_shndx"] != "SHN_ABS":
                raise ValueError(f"{path}: relative CRC for {symbol}")
            ns, = table.get_symbol_by_name("__kstrtabns_" + symbol)
            content = elf.get_section(ns["st_shndx"]).data()
            namespace = content[ns["st_value"]:].split(b"\0", 1)[0].decode()
            print(f"0x{crc['st_value']:08x}", symbol, path.stem, export, namespace, sep="\t")
