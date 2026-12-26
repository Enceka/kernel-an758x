#!/usr/bin/env python3
"""
Static ABI & symbol verifier for RouterOS v7 ARM64 .ko modules against
a built Linux 5.6.3 Module.symvers file.

Author: Enceka <enceka@yeah.net>
"""

import argparse
import os
import subprocess
import sys
import tempfile
from elftools.elf.elffile import ELFFile

EXPECTED_VERMAGIC = "5.6.3 SMP mod_unload aarch64"
REQUIRED_BUILTINS = {
    "xfrm6_tunnel_register",
    "xfrm6_tunnel_deregister",
    "do_trace_netlink_extack",
}

CORE_MODULES = set("""
    packet_hook.ko rb.ko flash-uefi.ko bridge2.ko bridge2_netfilter.ko
    switch.ko phy_helper.ko vxlan2.ko mpls_router.ko appmark.ko jiffies.ko
    logring.ko ticker.ko virtio_net.ko 8021q.ko wireguard.ko ebtables.ko
    bonding.ko tun.ko veth.ko xfrm_user.ko
""".split())


def extract_squashfs_from_npk(npk_path: str, out_sfs: str) -> None:
    data = open(npk_path, "rb").read()
    idx = data.find(b"hsqs")
    if idx == -1:
        raise RuntimeError(f"SquashFS magic 'hsqs' not found in {npk_path}")
    # NPK part 0x15 header precedes 'hsqs': [id:2][len:4]
    if idx >= 6:
        import struct
        part_id, part_size = struct.unpack_from("<HI", data, idx - 6)
        if part_id == 0x15 and idx + part_size <= len(data):
            open(out_sfs, "wb").write(data[idx:idx + part_size])
            return
    open(out_sfs, "wb").write(data[idx:])


def load_symvers(symvers_path: str):
    vmlinux_syms = set()
    mod_syms = {}
    with open(symvers_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 3:
                sym, mod = parts[1], parts[2]
                if mod == "vmlinux":
                    vmlinux_syms.add(sym)
                else:
                    mod_syms[sym] = mod
    return vmlinux_syms, mod_syms


def parse_modinfo(data: bytes) -> dict:
    info = {}
    for entry in data.split(b"\x00"):
        if b"=" in entry:
            k, v = entry.split(b"=", 1)
            info[k.decode("latin1")] = v.decode("latin1")
    return info


def audit_squashfs(sq_dir: str, vmlinux_syms: set, mod_syms: dict, check_all: bool) -> int:
    defined_by_ros_ko = set()
    undef_by_ros_ko = {}
    bad_vermagic = []

    for root, _, files in os.walk(sq_dir):
        for fn in files:
            if not fn.endswith(".ko"):
                continue
            kp = os.path.join(root, fn)
            rel = os.path.relpath(kp, sq_dir)
            with open(kp, "rb") as f:
                elf = ELFFile(f)
                mi = elf.get_section_by_name(".modinfo")
                if not mi:
                    raise ValueError(f"{rel}: missing .modinfo")
                vm = parse_modinfo(mi.data()).get("vermagic", "").strip()
                if vm != EXPECTED_VERMAGIC:
                    bad_vermagic.append((rel, vm))
                st = elf.get_section_by_name(".symtab")
                if not st:
                    raise ValueError(f"{rel}: missing .symtab")
                exports = elf.get_section_by_name("__ksymtab_strings")
                if exports:
                    defined_by_ros_ko.update(exports.data().decode("ascii").split("\0"))
                if not check_all and fn not in CORE_MODULES:
                    continue
                undefs = set()
                for sym in st.iter_symbols():
                    if not sym.name:
                        continue
                    if sym["st_shndx"] == "SHN_UNDEF" and sym["st_info"]["bind"] != "STB_WEAK":
                        undefs.add(sym.name)
                undef_by_ros_ko[rel] = undefs

    if bad_vermagic:
        print("ERROR: Modules with mismatched vermagic:")
        for rel, vm in bad_vermagic:
            print(f"  {rel}: '{vm}' (expected '{EXPECTED_VERMAGIC}')")
        return 1

    absent = CORE_MODULES - {os.path.basename(path) for path in undef_by_ros_ko}
    if absent:
        print("ERROR: Required modules absent:", ", ".join(sorted(absent)))
        return 1

    failures = 0
    checked = 0
    for rel, undefs in sorted(undef_by_ros_ko.items()):
        checked += 1
        missing = sorted(undefs - vmlinux_syms - defined_by_ros_ko)
        if not missing and not check_all:
            print(f"OK [{rel}]")
        if missing:
            failures += 1
            annotated = [
                f"{m} (in module {mod_syms[m]})" if m in mod_syms else m
                for m in missing
            ]
            print(f"MISSING [{rel}]: {', '.join(annotated)}")

    print(
        f"Audited {checked} RouterOS .ko modules against {len(vmlinux_syms)} "
        f"vmlinux exports: {failures} module(s) with unresolved symbols."
    )
    return 1 if failures else 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify RouterOS v7 .ko ABI against Module.symvers")
    ap.add_argument("--symvers", required=True, help="Path to built Linux 5.6.3 Module.symvers")
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("--npk", help="Path to routeros-7.x-arm64.npk")
    group.add_argument("--sq-dir", help="Path to pre-extracted squashfs directory")
    ap.add_argument("--all", action="store_true", help="Check all modules (default: 21 core/network modules)")
    args = ap.parse_args()

    vmlinux_syms, mod_syms = load_symvers(args.symvers)
    missing = REQUIRED_BUILTINS - vmlinux_syms
    if missing:
        print("ERROR: Required vmlinux exports absent:", ", ".join(sorted(missing)))
        return 1
    if args.sq_dir:
        return audit_squashfs(args.sq_dir, vmlinux_syms, mod_syms, args.all)

    with tempfile.TemporaryDirectory() as tmp:
        sfs = os.path.join(tmp, "root.sfs")
        sq_dir = os.path.join(tmp, "sq")
        extract_squashfs_from_npk(args.npk, sfs)
        subprocess.run(
            ["unsquashfs", "-f", "-d", sq_dir, sfs, "lib/modules/*", "bndl/*/lib/modules/*"],
            stdout=subprocess.DEVNULL,
            check=True,
        )
        return audit_squashfs(sq_dir, vmlinux_syms, mod_syms, args.all)


if __name__ == "__main__":
    sys.exit(main())
