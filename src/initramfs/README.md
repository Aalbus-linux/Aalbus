# Aalbus initramfs

A small initramfs for Aalbus, used instead of dracut. Dracut is written in
bash and would bring bash into the base system. This one is built from
parts the base already has:

| Part | What it does |
| --- | --- |
| `init` | `/init`, an mksh script: parses the kernel command line, mounts the root, hands over to s6-linux-init |
| `mdevd` (skarnet) | handles uevents; loads the driver for each device through its `MODALIAS` |
| `irtool.c` | one static C program for what mksh has no builtin for: `mount`, `umount`, `switch_root`, `modprobe`, `losetup`, `blkid`, `findfs`, `mkdir`, `sleep`, plus `mkcpio` for the build host |
| `mdevd.conf` | mdevd rules used inside the initramfs |
| `aalbus-mkinitramfs` | the generator, a POSIX sh script |

Nothing here needs bash, GNU cpio, kmod or busybox. A full image with the
storage and filesystem modules of a generic kernel is about 6 MB with zstd;
without modules it is about 230 KB with xz.

## Build and install

```sh
make                      # builds irtool (static) with $CC
make install PREFIX=/usr  # sbin/irtool, sbin/aalbus-mkinitramfs, share/aalbus-initramfs/
```

On a glibc host, build irtool against musl, for example
`make CC=musl-gcc CPPFLAGS=-I/path/to/linux-headers`.

## Make an image

```sh
aalbus-mkinitramfs -k 6.12.1 -o /boot/initramfs-6.12.1.img
aalbus-mkinitramfs -r /path/to/staged/rootfs -k 6.12.1 -o initramfs.img
```

`mksh`, `mdevd`, `mdevd-coldplug` and `irtool` are taken from `PATH`
(override with `MKSH=`, `MDEVD=`, `MDEVD_COLDPLUG=`, `IRTOOL=`). If they
are dynamic, their shared libraries are copied too.

Modules: everything under the storage drivers (ATA, SCSI, NVMe, virtio,
MMC, MD, USB host and storage, HID keyboards) and the filesystems
(squashfs, overlayfs, isofs, ext4, FAT, XFS, btrfs, f2fs), plus their
dependencies. `-a mod1,mod2` adds more, `-A` takes every module.
Compressed modules are decompressed when the matching tool is installed.

Set `SOURCE_DATE_EPOCH` for reproducible images: the same inputs give a
byte-identical image.

`src/mkiso/mkiso.sh` calls the generator when INITRD is `auto`.

## Kernel command line

| Option | Meaning |
| --- | --- |
| `root=` | `/dev/sda2`, `LABEL=name` or `UUID=...` |
| `rootfstype=` | default: probed (ext2/3/4, xfs, btrfs, vfat, iso9660, squashfs) |
| `rootflags=` | extra mount options |
| `ro` / `rw` | read-only (default) or read-write root |
| `init=` | default `/sbin/init` |
| `aalbus.live=1` | live boot: find the medium, mount `/live/root.squashfs` under a tmpfs overlay |
| `aalbus.live.dev=` | the medium, default `LABEL=AALBUS` (the label `mkiso.sh` writes) |
| `aalbus.live.img=` | squashfs path on the medium, default `/live/root.squashfs` |
| `aalbus.live.size=` | size of the tmpfs for live writes, default `50%` |
| `aalbus.modules=a,b` | load these modules early |
| `aalbus.timeout=N` | seconds to wait for the root device, default 30 |
| `aalbus.break=premount` / `preswitch` | stop in a shell at that point |
| `aalbus.debug` | `set -x` in `/init` |
| `modprobe.blacklist=a,b` | do not auto-load these modules |
| `module.param=value` | passed to the module when irtool loads it |

If the root cannot be mounted, `/init` starts a shell. Mount the root on
`/newroot` by hand and leave the shell to continue.

## Hand-over to s6

Before `switch_root`, `/dev`, `/proc`, `/sys` and `/run` are moved into
the new root. The live mounts stay visible under `/run/aalbus/`
(`medium`, `ro`, `rw`). Build the s6-linux-init configuration with
`s6-linux-init-maker -n` so that it keeps that `/run`. Without `-n`,
s6-linux-init mounts a fresh tmpfs over `/run`: booting still works, but
the live mounts are hidden and it prints a warning when its unmount of
`/run` fails.

The initramfs stops its own mdevd before the hand-over, so the real system
needs its own mdevd service (s6-rc) for hotplug after boot.

## Not supported yet

- `PARTUUID=` and `PARTLABEL=` roots
- encrypted (LUKS) or LVM roots, and network roots
- firmware files (drivers that need firmware this early will not load)
- copying the live image to RAM (`toram`)
- quoted values with spaces on the kernel command line

## How it was tested

See `docs/RESTART-PLAN.md`, section 6.
