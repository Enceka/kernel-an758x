#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Build a RouterOS v7 ARM64 RAMBoot initramfs (and optional U-Boot FIT .itb)
# without requiring root privileges or loop mounts (uses sgdisk + mke2fs -d).
#
# Author: Enceka <enceka@yeah.net>

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

MAIN_NPK=""
OPTION_NPK=""
FLASH_MODULE=""
EXTRA_NPKS=()
OUT_DIR="$SCRIPT_DIR/out"
KERNEL_IMAGE=""
DTB_FILE=""
LOAD_ADDR="0x8a000000"
DISK_MB=128
ADMIN_PASS=""
BOARD_NAME="qemu-arm64"

usage() {
	cat <<EOF
Usage: $(basename "$0") --npk <routeros-7.x-arm64.npk> [options]

Options:
  --npk <file>          Patched main routeros-7.x-arm64.npk (required)
  --option-npk <file>   Optional option-7.x-arm64.npk (shell/busybox/keygen)
  --flash-module <ko>   Matching flash-uefi.ko (required for non-EFI QEMU)
  --extra-npk <file>    Additional .npk to preinstall (repeatable)
  --kernel <Image>      Built ARM64 Linux 5.6.3 Image (if set with --dtb, builds .itb)
  --dtb <file.dtb>      Board DTB for FIT image packaging
  --load-addr <hex>     FIT kernel load/entry address (default: 0x8a000000)
  --disk-mb <MB>        Virtual RAM disk size in MiB (default: 128)
  --admin-pass <pass>   Optional initial admin password via /rw/autorun.scr
  --board-name <name>   Output prefix (default: qemu-arm64)
  --out-dir <dir>       Output directory (default: tools/routeros/out)
EOF
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		--npk) MAIN_NPK="$2"; shift 2 ;;
		--option-npk) OPTION_NPK="$2"; shift 2 ;;
		--flash-module) FLASH_MODULE="$2"; shift 2 ;;
		--extra-npk) EXTRA_NPKS+=("$2"); shift 2 ;;
		--kernel) KERNEL_IMAGE="$2"; shift 2 ;;
		--dtb) DTB_FILE="$2"; shift 2 ;;
		--load-addr) LOAD_ADDR="$2"; shift 2 ;;
		--disk-mb) DISK_MB="$2"; shift 2 ;;
		--admin-pass) ADMIN_PASS="$2"; shift 2 ;;
		--board-name) BOARD_NAME="$2"; shift 2 ;;
		--out-dir) OUT_DIR="$2"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		*) echo "Unknown option: $1" >&2; usage; exit 1 ;;
	esac
done

[[ -f "$MAIN_NPK" ]] || { echo "ERROR: --npk file not found: $MAIN_NPK" >&2; exit 1; }

if [[ "$BOARD_NAME" == qemu-arm64 && -z "$FLASH_MODULE" ]]; then
	FLASH_MODULE="$(dirname "$MAIN_NPK")/sq/lib/modules/5.6.3/misc/flash-uefi.ko"
fi
if [[ -n "$FLASH_MODULE" && ! -f "$FLASH_MODULE" ]]; then
	echo "ERROR: provide --flash-module from the matching NPK: $FLASH_MODULE" >&2
	exit 1
fi
command -v mkfs.fat >/dev/null || { echo "ERROR: mkfs.fat (dosfstools) required" >&2; exit 1; }

mkdir -p "$OUT_DIR"
WORK="$(mktemp -d "$OUT_DIR/.work.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

echo "[1/5] Extracting stage-2 patched initrd from $(basename "$MAIN_NPK")..."
python3 - "$MAIN_NPK" "$WORK/patched_initrd.cpio" <<'PY'
import lzma, struct, sys, zlib

npk_data = open(sys.argv[1], "rb").read()
out_cpio = sys.argv[2]

# Parse NPK parts to find FILE_CONTAINER (0x04) -> boot/kernel -> 2nd XZ stream
pos = 8
fc_raw = None
while pos + 6 <= len(npk_data):
    pid, plen = struct.unpack_from("<HI", npk_data, pos)
    pos += 6
    pdata = npk_data[pos:pos + plen]
    pos += plen
    if pid == 0x04:
        fc_raw = zlib.decompress(pdata)
        break

if fc_raw is None:
    raise RuntimeError("NPK FILE_CONTAINER (0x04) not found")

# Locate boot/kernel inside FILE_CONTAINER
marker = b"boot/kernel"
idx = fc_raw.find(marker)
if idx == -1:
    raise RuntimeError("boot/kernel not found in FILE_CONTAINER")
# NpkFileItem layout before name: ... [data_len:4][name_len:2][name] -> data follows name
klen = struct.unpack_from("<I", fc_raw, idx - 6)[0]
koff = idx + len(marker)
kdata = fc_raw[koff:koff + klen]

XZ_HDR = b"\xFD7zXZ\x00\x00\x01"
XZ_FTR = b"\x00\x00\x00\x00\x01\x59\x5A"
s0 = kdata.find(XZ_HDR)
e0 = kdata.find(XZ_FTR, s0) + len(XZ_FTR)
s1 = kdata.find(XZ_HDR, e0)
e1 = kdata.find(XZ_FTR, s1) + len(XZ_FTR)
if s1 == -1:
    raise RuntimeError("Second XZ stream (initrd) not found in boot/kernel")

open(out_cpio, "wb").write(lzma.decompress(kdata[s1:e1]))
PY

echo "[2/5] Compiling static stage-1 preinit..."
${CC:-gcc} -O2 -Wall -Wextra -static -o "$WORK/preinit" "$SCRIPT_DIR/preinit.c"
strip "$WORK/preinit"

echo "[3/5] Building sparse ${DISK_MB} MiB CHR RAM disk image..."
ROS_ROOT="$WORK/ros_part"
mkdir -p "$ROS_ROOT/var/pdb/system" "$ROS_ROOT/boot" "$ROS_ROOT/rw/disk"
cp "$MAIN_NPK" "$ROS_ROOT/var/pdb/system/image"

if [[ -n "$OPTION_NPK" ]]; then
	mkdir -p "$ROS_ROOT/var/pdb/option"
	cp "$OPTION_NPK" "$ROS_ROOT/var/pdb/option/image"
fi

for extra in "${EXTRA_NPKS[@]}"; do
	[[ -f "$extra" ]] || { echo "ERROR: extra npk not found: $extra" >&2; exit 1; }
	bn="$(basename "$extra")"
	pkg="${bn%%-[0-9]*}"
	mkdir -p "$ROS_ROOT/var/pdb/$pkg"
	cp "$extra" "$ROS_ROOT/var/pdb/$pkg/image"
done

cat > "$ROS_ROOT/rw/disk/rc.local" <<'EOF'
#!/bin/sh
# Executed before RouterOS loader starts (RAMBoot mode).
echo "RouterOS RAMBoot rc.local initialized"
EOF
chmod 0755 "$ROS_ROOT/rw/disk/rc.local"

if [[ -n "$ADMIN_PASS" ]]; then
	cat > "$ROS_ROOT/rw/autorun.scr" <<EOF
/user set admin password="$ADMIN_PASS"
EOF
fi

DISK_IMG="$WORK/ros_disk.img"
truncate -s "${DISK_MB}M" "$DISK_IMG"
TOTAL_SECTORS=$(( DISK_MB * 2048 ))
P2_START=65536
P2_END=$(( (TOTAL_SECTORS - 4096) / 8 * 8 - 1 ))
P2_SECTORS=$(( P2_END - P2_START + 1 ))
P2_BYTES=$(( P2_SECTORS * 512 ))

sgdisk --set-alignment=1 \
	--new=1:34:65535 --typecode=1:EF00 --change-name=1:"RouterOS Boot" \
	--new=2:${P2_START}:${P2_END} --typecode=2:8300 --change-name=2:"RouterOS" \
	--hybrid=1:2:EE \
	"$DISK_IMG" >/dev/null

# Enable CHR mode (offset 336 = 0x01), active boot flag (446 = 0x80), Linux type (450 = 0x83)
printf '\x01' | dd of="$DISK_IMG" bs=1 seek=336 conv=notrunc status=none
printf '\x80' | dd of="$DISK_IMG" bs=1 seek=446 conv=notrunc status=none
printf '\x83' | dd of="$DISK_IMG" bs=1 seek=450 conv=notrunc status=none

# Stage two mounts partition one as VFAT even on direct kernel boots.
truncate -s "$(( (P2_START - 34) * 512 ))" "$WORK/p1.fat"
mkfs.fat -F 16 -n ROSBOOT "$WORK/p1.fat" >/dev/null
dd if="$WORK/p1.fat" of="$DISK_IMG" bs=512 seek=34 conv=notrunc,sparse status=none

P2_IMG="$WORK/p2.ext4"
truncate -s "$P2_BYTES" "$P2_IMG"
/usr/sbin/mke2fs -q -t ext4 -F -m 0 -L "RouterOS" -d "$ROS_ROOT" "$P2_IMG"
dd if="$P2_IMG" of="$DISK_IMG" bs=512 seek=${P2_START} conv=notrunc,sparse status=none

echo "[4/5] Packing composite initramfs.cpio.xz..."
INITRAMFS_OUT="$OUT_DIR/${BOARD_NAME}-initramfs.cpio.xz"
python3 - "$WORK/patched_initrd.cpio" "$WORK/preinit" "$DISK_IMG" "$FLASH_MODULE" <<'PY' | xz -C crc32 -1 -T0 > "$WORK/initramfs.cpio.xz"
import sys

orig_cpio = open(sys.argv[1], "rb").read()
preinit_data = open(sys.argv[2], "rb").read()
disk_data = open(sys.argv[3], "rb").read()

out = sys.stdout.buffer

def align4(n: int) -> int:
    return (4 - (n % 4)) % 4

def write_newc_entry(name: bytes, mode: int, data: bytes, ino: int, rdev_maj: int = 0, rdev_min: int = 0, nlink: int = 1):
    namesize = len(name) + 1
    hdr = (
        f"070701{ino:08X}{mode:08X}{0:08X}{0:08X}{nlink:08X}{0:08X}"
        f"{len(data):08X}{0:08X}{0:08X}{rdev_maj:08X}{rdev_min:08X}"
        f"{namesize:08X}{0:08X}"
    ).encode("ascii")
    out.write(hdr)
    out.write(name + b"\x00")
    out.write(b"\x00" * align4(110 + namesize))
    if data:
        out.write(data)
        out.write(b"\x00" * align4(len(data)))

# Copy all entries from patched_initrd.cpio except TRAILER!!!, renaming 'init' -> 'init.ros'
pos = 0
found_init = False
max_ino = 1000
while pos + 110 <= len(orig_cpio):
    if orig_cpio[pos:pos + 6] != b"070701":
        raise RuntimeError(f"Invalid CPIO newc magic at {pos}")
    hdr = orig_cpio[pos:pos + 110]
    ino = int(hdr[6:14], 16)
    if ino > max_ino:
        max_ino = ino
    filesize = int(hdr[54:62], 16)
    namesize = int(hdr[94:102], 16)
    name_start = pos + 110
    name = orig_cpio[name_start:name_start + namesize - 1]
    data_start = name_start + namesize + align4(110 + namesize)
    data = orig_cpio[data_start:data_start + filesize]
    pos = data_start + filesize + align4(filesize)

    if name == b"TRAILER!!!":
        break
    if name in (b"init", b"./init"):
        found_init = True
        new_name = b"init.ros"
        mode = int(hdr[14:22], 16)
        write_newc_entry(new_name, mode, data, ino)
    else:
        # Preserve original entry bytes verbatim (including char/block device rdev)
        out.write(hdr)
        out.write(name + b"\x00")
        out.write(b"\x00" * align4(110 + namesize))
        if filesize:
            out.write(data)
            out.write(b"\x00" * align4(filesize))

if not found_init:
    raise RuntimeError("Stage two /init missing")
write_newc_entry(b"init", 0o100755, preinit_data, max_ino + 1)
write_newc_entry(b"ros_disk.img", 0o100644, disk_data, max_ino + 2)
if sys.argv[4]:
    with open(sys.argv[4], "rb") as module:
        write_newc_entry(b"flash-uefi.ko", 0o100600, module.read(), max_ino + 3)
write_newc_entry(b"TRAILER!!!", 0, b"", 0)
PY
mv "$WORK/initramfs.cpio.xz" "$INITRAMFS_OUT"
ls -lh "$INITRAMFS_OUT"

if [[ -n "$KERNEL_IMAGE" && -n "$DTB_FILE" ]]; then
	echo "[5/5] Building U-Boot FIT image..."
	[[ -f "$KERNEL_IMAGE" ]] || { echo "ERROR: kernel not found: $KERNEL_IMAGE" >&2; exit 1; }
	[[ -f "$DTB_FILE" ]] || { echo "ERROR: DTB not found: $DTB_FILE" >&2; exit 1; }

	xz --format=lzma -6 -c "$KERNEL_IMAGE" > "$WORK/Image.lzma"
	cp "$DTB_FILE" "$WORK/board.dtb"
	cp "$INITRAMFS_OUT" "$WORK/initrd.cpio.xz"

	cat > "$WORK/fit.its" <<EOF
/dts-v1/;

/ {
	description = "RouterOS v7 ARM64 RAMBoot FIT for ${BOARD_NAME}";
	#address-cells = <1>;

	images {
		kernel-1 {
			description = "Linux 5.6.3 RouterOS ARM64";
			data = /incbin/("Image.lzma");
			type = "kernel";
			arch = "arm64";
			os = "linux";
			compression = "lzma";
			load = <${LOAD_ADDR}>;
			entry = <${LOAD_ADDR}>;
			hash-1 {
				algo = "crc32";
			};
			hash-2 {
				algo = "sha1";
			};
		};

		initrd-1 {
			description = "RouterOS v7 RAMBoot initramfs";
			data = /incbin/("initrd.cpio.xz");
			type = "ramdisk";
			arch = "arm64";
			os = "linux";
			compression = "none";
			hash-1 {
				algo = "crc32";
			};
			hash-2 {
				algo = "sha1";
			};
		};

		fdt-1 {
			description = "Flattened Device Tree (${BOARD_NAME})";
			data = /incbin/("board.dtb");
			type = "flat_dt";
			arch = "arm64";
			compression = "none";
			hash-1 {
				algo = "crc32";
			};
			hash-2 {
				algo = "sha1";
			};
		};
	};

	configurations {
		default = "config-1";
		config-1 {
			description = "RouterOS RAMBoot (${BOARD_NAME})";
			kernel = "kernel-1";
			ramdisk = "initrd-1";
			fdt = "fdt-1";
		};
	};
};
EOF

	FIT_OUT="$OUT_DIR/ros-${BOARD_NAME}.itb"
	mkimage -f "$WORK/fit.its" "$FIT_OUT" >/dev/null
	ls -lh "$FIT_OUT"
else
	echo "[5/5] Skipping FIT build (--kernel / --dtb not provided)."
fi
