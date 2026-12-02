#!/usr/bin/env python3
"""Build and self-verify a Samsung Android Boot Image v4 (kernel-only) boot.img.

Samsung Galaxy S23 (SM8550), S24 (SM8650), and S25 (SM8750) are GKI init_boot
devices using boot image header v4 where the `boot` partition contains only the
uncompressed ARM64 kernel Image (ramdisk_size=0, empty cmdline) followed by the
16-byte Samsung `SEANDROIDENFORCE` trailer. Generic ramdisk lives in init_boot
and vendor ramdisk/DTB/cmdline live in vendor_boot.
"""
from pathlib import Path
import argparse
import hashlib
import re
import struct
import sys

BOOT_MAGIC = b'ANDROID!'
HEADER_VERSION = 4
HEADER_SIZE = 1584  # AOSP boot_img_hdr_v4 size
PAGESIZE = 4096
CMDLINE_SIZE = 1536
SEANDROID_TRAILER = b'SEANDROIDENFORCE'


def encode_os_version(os_version: str, os_patch_level: str) -> int:
    m_ver = re.fullmatch(r'(\d+)\.(\d+)\.(\d+)', os_version)
    if not m_ver:
        raise ValueError(f'Invalid --os-version {os_version!r} (expected A.B.C, e.g. 14.0.0)')
    a, b, c = (int(x) for x in m_ver.groups())
    if not (0 <= a < 128 and 0 <= b < 128 and 0 <= c < 128):
        raise ValueError(f'Out-of-range --os-version {os_version!r}')

    m_pl = re.fullmatch(r'(\d{4})-(\d{2})', os_patch_level)
    if not m_pl:
        raise ValueError(f'Invalid --os-patch-level {os_patch_level!r} (expected YYYY-MM)')
    year, month = (int(x) for x in m_pl.groups())
    if not (2000 <= year <= 2127 and 1 <= month <= 12):
        raise ValueError(f'Out-of-range --os-patch-level {os_patch_level!r}')

    os_ver_bits = (a << 14) | (b << 7) | c
    os_pl_bits = ((year - 2000) << 4) | month
    return (os_ver_bits << 11) | os_pl_bits


def decode_os_version(word: int) -> tuple[str, str]:
    osv = word >> 11
    a, b, c = (osv >> 14) & 0x7f, (osv >> 7) & 0x7f, osv & 0x7f
    osp = word & 0x7ff
    year, month = 2000 + ((osp >> 4) & 0x7f), osp & 0xf
    return f'{a}.{b}.{c}', f'{year:04d}-{month:02d}'


def page_align(size: int) -> int:
    return ((size + PAGESIZE - 1) // PAGESIZE) * PAGESIZE


def validate_arm64_image(kernel: bytes, label: str) -> None:
    if len(kernel) < 0x40:
        raise ValueError(f'{label}: too small ({len(kernel)} bytes) to be an arm64 Image')
    if kernel[0x38:0x3c] != b'ARM\x64':
        raise ValueError(f'{label}: missing ARM64 magic at offset 0x38 (got {kernel[0x38:0x3c]!r})')


def build_boot_img(kernel_path: Path, output_path: Path, os_version: str, os_patch_level: str) -> dict:
    kernel = kernel_path.read_bytes()
    validate_arm64_image(kernel, str(kernel_path))
    os_word = encode_os_version(os_version, os_patch_level)

    hdr = struct.pack(
        f'<8sIIII16sI{CMDLINE_SIZE}sI',
        BOOT_MAGIC,
        len(kernel),
        0,               # ramdisk_size = 0 (kernel-only init_boot GKI device)
        os_word,
        HEADER_SIZE,
        bytes(16),       # reserved[4]
        HEADER_VERSION,
        bytes(CMDLINE_SIZE),
        0,               # signature_size = 0 (unsigned)
    )
    assert len(hdr) == HEADER_SIZE
    hdr_page = hdr + bytes(PAGESIZE - len(hdr))
    kernel_padded = kernel + bytes(page_align(len(kernel)) - len(kernel))
    image = hdr_page + kernel_padded + SEANDROID_TRAILER

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(image)

    info = verify_boot_img(output_path, expected_kernel=kernel,
                           expected_os_version=os_version,
                           expected_os_patch_level=os_patch_level)
    return info


def verify_boot_img(
    boot_path: Path,
    expected_kernel: bytes | None = None,
    expected_os_version: str | None = None,
    expected_os_patch_level: str | None = None,
) -> dict:
    data = boot_path.read_bytes()
    if len(data) < PAGESIZE + len(SEANDROID_TRAILER):
        raise ValueError(f'{boot_path}: truncated boot.img ({len(data)} bytes)')
    if data[:8] != BOOT_MAGIC:
        raise ValueError(f'{boot_path}: bad magic {data[:8]!r}')

    kernel_size, ramdisk_size, os_word, header_size = struct.unpack('<IIII', data[8:24])
    header_version = struct.unpack('<I', data[40:44])[0]
    cmdline = data[44:44 + CMDLINE_SIZE].split(b'\x00', 1)[0]
    sig_size = struct.unpack('<I', data[1580:1584])[0]

    if header_version != HEADER_VERSION:
        raise ValueError(f'{boot_path}: header_version={header_version}, expected {HEADER_VERSION}')
    if header_size != HEADER_SIZE:
        raise ValueError(f'{boot_path}: header_size={header_size}, expected {HEADER_SIZE}')
    if ramdisk_size != 0:
        raise ValueError(f'{boot_path}: ramdisk_size={ramdisk_size}, expected 0')
    if cmdline:
        raise ValueError(f'{boot_path}: non-empty cmdline {cmdline!r}')
    if sig_size != 0:
        raise ValueError(f'{boot_path}: unexpected signature_size={sig_size}')

    got_osv, got_osp = decode_os_version(os_word)
    if expected_os_version and got_osv != expected_os_version:
        raise ValueError(f'{boot_path}: os_version={got_osv}, expected {expected_os_version}')
    if expected_os_patch_level and got_osp != expected_os_patch_level:
        raise ValueError(f'{boot_path}: os_patch_level={got_osp}, expected {expected_os_patch_level}')

    kernel_end = PAGESIZE + page_align(kernel_size)
    if len(data) != kernel_end + len(SEANDROID_TRAILER):
        raise ValueError(f'{boot_path}: size={len(data)}, expected {kernel_end + len(SEANDROID_TRAILER)}')
    trailer = data[kernel_end:]
    if trailer != SEANDROID_TRAILER:
        raise ValueError(f'{boot_path}: missing SEANDROIDENFORCE trailer (got {trailer!r})')

    embedded = data[PAGESIZE:PAGESIZE + kernel_size]
    validate_arm64_image(embedded, f'{boot_path}[kernel]')
    if expected_kernel is not None and embedded != expected_kernel:
        raise ValueError(f'{boot_path}: embedded kernel does not match input Image byte-for-byte')

    return {
        'path': str(boot_path),
        'size': len(data),
        'sha256': hashlib.sha256(data).hexdigest(),
        'kernel_size': kernel_size,
        'kernel_sha256': hashlib.sha256(embedded).hexdigest(),
        'header_version': header_version,
        'os_version': got_osv,
        'os_patch_level': got_osp,
        'seandroid': True,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description='Pack/verify Samsung v4 kernel-only boot.img')
    ap.add_argument('--kernel', type=Path, help='Uncompressed arm64 Image input')
    ap.add_argument('--output', type=Path, help='Output boot.img path')
    ap.add_argument('--os-version', default='14.0.0', help='Android OS version A.B.C (default: 14.0.0)')
    ap.add_argument('--os-patch-level', default='2026-12', help='Security patch level YYYY-MM')
    ap.add_argument('--verify', type=Path, help='Verify an existing boot.img instead of packing')
    args = ap.parse_args()

    try:
        if args.verify:
            info = verify_boot_img(args.verify)
        else:
            if not args.kernel or not args.output:
                ap.error('--kernel and --output are required unless --verify is used')
            info = build_boot_img(args.kernel, args.output, args.os_version, args.os_patch_level)
    except ValueError as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 1

    print(
        f"boot.img OK: {info['path']} ({info['size']} bytes, hdr=v{info['header_version']}, "
        f"os={info['os_version']}/{info['os_patch_level']}, SEANDROIDENFORCE, sha256={info['sha256'][:16]}...)"
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
