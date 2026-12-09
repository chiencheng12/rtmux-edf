# EDF on QEMU: evidence

Evidence for the QEMU-only EDF prototype described in
`docs/temporal-partitioning-feasibility.md` ("QEMU-only EDF prototype") and
`docs/edf-design.md`. Every result here holds only for the configuration
below and is expressed in instruction-count time.

## Configuration

| Field | Value |
|-------|-------|
| QEMU version | 11.1.4 |
| QEMU path | `$HOME/opt/qemu-11.1.4/bin/qemu-system-riscv64` (built from the 11.1.4 release tarball, `--target-list=riscv64-softmmu --enable-slirp`) |
| OpenSBI | QEMU's bundled firmware (`-bios default`): `share/qemu/opensbi-riscv64-generic-fw_dynamic.bin`, version 1.8 per `roms/opensbi/include/sbi/sbi_version.h` |
| OpenSBI SHA-256 | `894e2aef99590fc07ec6c60ab00282b8bc5d5d5bb2a1d0c6ada0c52df24274c0` |
| Kernel commit | `6485811afb7b9f66de01d881f98c27cb8c8b7121` plus the Task A changes |
| `.config` SHA-256 | `77a8d0b442b101a08775da1959f94858a10a9d3db64a4fac8793508f053a1ba9` (`make defconfig`) |
| `CONFIG_TIMER_HZ` | 1000 |
| Toolchain | xPack GNU RISC-V Embedded GCC 15.2.0 (`riscv-none-elf-`), Ubuntu LLD 18.1.3 |
| make | GNU Make 4.3 |
| Python | 3.12.3 |
| Host OS | Ubuntu 24.04.5 LTS on WSL2, kernel 6.18.58.1-microsoft-standard-WSL2, Windows 11 10.0.26200 |
| Guest RAM | 256 MiB (`EMU_MEM_MB` default) |
| RTC base | 2027-01-01T00:00:00 (`scripts/emu.sh` default under `EMU_ICOUNT`) |

Boot command line for `E(1)` (`EMU_ICOUNT=1 CPUS=1 scripts/emu.sh`; build
paths shortened to `build/`):

```
qemu-system-riscv64 -no-user-config -nodefaults -machine virt,graphics=off \
  -bios default -kernel build/arch/riscv/rtmux-kernel -m 256M -smp 1 \
  -drive file=build/images/nvme.img,if=none,format=raw,id=nvm0 \
  -device nvme,drive=nvm0,serial=rtmux-test \
  -netdev user,id=rtmuxnet \
  -device virtio-net-device,netdev=rtmuxnet,mac=52:54:00:12:34:56 \
  -device pci-serial,chardev=pci-ser -chardev null,id=pci-ser \
  -initrd build/initramfs.cpio \
  -accel tcg,thread=single -icount shift=1,sleep=off \
  -rtc clock=vm,base=2027-01-01T00:00:00 \
  -nographic -display none -vga none \
  -chardev stdio,id=rtmux-stdio,signal=off,mux=on \
  -serial chardev:rtmux-stdio -mon chardev=rtmux-stdio,mode=readline \
  -append "-Dsbi -T rtmux.icount=1 mainfs=/dev/nvme0n1p8"
```

`E(s, m)` changes only `shift=s` and `-smp m`.

## Open items

- `make check-emu-headless`: `scripts/emu-headless-test.sh` and the hunt-hang
  artifact check pass; `tests/qemu-regress/shutdown.sh` fails at its
  late-query case (`grep: late-queries: No such file or directory`). It fails
  the same way on the unmodified `6485811` tree on this host, so it is not
  caused by the Task A changes; cause not yet found.
