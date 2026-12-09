#!/bin/sh
#
# mkiso.sh - build a hybrid BIOS/UEFI install ISO for Aalbus.
#
# STATUS: PARTLY TESTED. The ISO layout, the label and the initramfs were
# boot-tested in QEMU with the kernel passed directly (-kernel/-initrd), see
# docs/RESTART-PLAN.md. The Limine part (BIOS and UEFI boot of the image
# itself) has not been run yet.
#
# Inputs:
#   ROOTFS    directory holding the populated root filesystem
#             (produced by installing the `base` metapackage into a staging dir)
#   KERNEL    kernel image (vmlinuz) to place on the medium
#   INITRD    initramfs image that mounts the squashfs root, or "auto" to
#             build one with aalbus-mkinitramfs (src/initramfs) from the modules
#             in ROOTFS/lib/modules
#   OUT       output ISO path
#
# Environment:
#   LIMINE_BIOS_CD   path to limine-bios-cd.bin   (required)
#   LIMINE_UEFI_CD   path to limine-uefi-cd.bin   (required)
#   LIMINE_BIN       path to the `limine` tool    (optional; used to make
#                    the image BIOS-bootable from a hybrid MBR)
#   CMDLINE          kernel command line (default: "aalbus.live=1 quiet")
#   LABEL            ISO volume label (default: AALBUS). The initramfs finds
#                    the medium by this label (aalbus.live.dev=LABEL=...).
#   KVER             kernel release for INITRD=auto, if ROOTFS holds several
#   MKINITRAMFS      aalbus-mkinitramfs to use for INITRD=auto (default: from PATH,
#                    else the copy next to this script in the source tree)
#
# Layout written to the ISO:
#   /live/root.squashfs   the root filesystem, zstd-compressed
#   /boot/vmlinuz         kernel
#   /boot/initramfs.img   initramfs
#   /boot/limine/         bootloader files and limine.conf
#   /EFI/BOOT/            UEFI boot files (inside the limine-uefi-cd.bin image)

set -eu

die() {
	echo "mkiso: $*" >&2
	exit 1
}

usage() {
	echo "usage: $0 ROOTFS KERNEL INITRD OUT" >&2
	exit 2
}

[ $# -eq 4 ] || usage
ROOTFS=$1
KERNEL=$2
INITRD=$3
OUT=$4
LABEL=${LABEL:-AALBUS}
CMDLINE=${CMDLINE:-aalbus.live=1 quiet}
[ "$LABEL" = AALBUS ] || CMDLINE="$CMDLINE aalbus.live.dev=LABEL=$LABEL"

[ -d "$ROOTFS" ] || die "rootfs not a directory: $ROOTFS"
[ -f "$KERNEL" ] || die "kernel not found: $KERNEL"
[ "$INITRD" = auto ] || [ -f "$INITRD" ] || die "initramfs not found: $INITRD"
[ -n "${LIMINE_BIOS_CD:-}" ] && [ -f "$LIMINE_BIOS_CD" ] || die "set LIMINE_BIOS_CD"
[ -n "${LIMINE_UEFI_CD:-}" ] && [ -f "$LIMINE_UEFI_CD" ] || die "set LIMINE_UEFI_CD"

for tool in mksquashfs xorriso; do
	command -v "$tool" >/dev/null 2>&1 || die "required tool missing: $tool"
done

WORK=$(mktemp -d "${TMPDIR:-/var/tmp}/mkiso.XXXXXX") || die "mktemp failed"
trap 'rm -rf "$WORK"' EXIT INT TERM

ISO_TREE=$WORK/iso
mkdir -p "$ISO_TREE/live" "$ISO_TREE/boot/limine"

echo "mkiso: building squashfs root"
# -one-file-system keeps us from pulling in mounts (e.g. /proc) under ROOTFS.
mksquashfs "$ROOTFS" "$ISO_TREE/live/root.squashfs" \
	-comp zstd -noappend -one-file-system -no-progress

echo "mkiso: copying kernel and initramfs"
cp "$KERNEL" "$ISO_TREE/boot/vmlinuz"
if [ "$INITRD" = auto ]; then
	if [ -z "${KVER:-}" ]; then
		set -- "$ROOTFS"/lib/modules/*/modules.dep
		[ $# -eq 1 ] && [ -f "$1" ] ||
			die "INITRD=auto: set KVER (found $# kernels in $ROOTFS/lib/modules)"
		KVER=$(basename "$(dirname "$1")")
	fi
	if [ -z "${MKINITRAMFS:-}" ]; then
		MKINITRAMFS=$(command -v aalbus-mkinitramfs 2>/dev/null) ||
			MKINITRAMFS="$(dirname "$0")/../initramfs/aalbus-mkinitramfs"
	fi
	echo "mkiso: building initramfs for $KVER with $MKINITRAMFS"
	sh "$MKINITRAMFS" -r "$ROOTFS" -k "$KVER" -o "$ISO_TREE/boot/initramfs.img"
else
	cp "$INITRD" "$ISO_TREE/boot/initramfs.img"
fi

echo "mkiso: writing bootloader configuration"
# Limine configuration syntax, as used by Limine 5.x and later. Check it
# against the Limine version actually packaged.
cat > "$ISO_TREE/boot/limine/limine.conf" <<EOF
timeout: 5

/Aalbus
    protocol: linux
    path: boot():/boot/vmlinuz
    module_path: boot():/boot/initramfs.img
    cmdline: $CMDLINE
EOF

cp "$LIMINE_BIOS_CD" "$ISO_TREE/boot/limine/limine-bios-cd.bin"
cp "$LIMINE_UEFI_CD" "$ISO_TREE/boot/limine/limine-uefi-cd.bin"

echo "mkiso: creating ISO $OUT"
# Follows the layout Limine documents for hybrid BIOS/UEFI images.
xorriso -as mkisofs \
	-b boot/limine/limine-bios-cd.bin \
	-no-emul-boot -boot-load-size 4 -boot-info-table \
	-eltorito-alt-boot \
	-e boot/limine/limine-uefi-cd.bin \
	-no-emul-boot \
	-isohybrid-gpt-basdat \
	-V "$LABEL" \
	-o "$OUT" \
	"$ISO_TREE"

if [ -n "${LIMINE_BIN:-}" ]; then
	echo "mkiso: installing BIOS hybrid MBR"
	"$LIMINE_BIN" bios-install "$OUT"
else
	echo "mkiso: LIMINE_BIN not set, skipping bios-install (image is UEFI-only)"
fi

echo "mkiso: done: $OUT"
