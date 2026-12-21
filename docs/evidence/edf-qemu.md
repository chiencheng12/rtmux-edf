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
| OpenSBI | v1.8.1, from the banner in the guest log (`OpenSBI v1.8.1`); QEMU's bundled firmware (`-bios default`, `$BIOS` unset): `<QEMU prefix>/share/qemu/opensbi-riscv64-generic-fw_dynamic.bin` |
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

Guest command line: the guest prints `Boot command line: -Dsbi -T
rtmux.icount=1 mainfs=/dev/nvme0n1p8` at boot (`build/lkl-logs/boot-1.log`,
line 75), the same string as the `-append` above. `cat /sys/cmdline` in the
guest needs a login at the `login:` prompt, so the boot-log line is the
recorded source. Without `EMU_ICOUNT`, `emu.sh` passes no `-rtc` option and
ignores `EMU_RTC_BASE`.

## Host clock

The host wall clock must be synchronized and must not step during a run.
The runner's timeouts use wall-clock seconds, so a clock that jumps makes
`tests/qemu-regress/shutdown.sh` fail at random. On this host the Windows
clock was 244 s fast with the Windows Time service stopped; WSL followed it
while its own NTP client pulled it back, so the WSL clock stepped by about
240 s in both directions, and the shutdown test failed 3 of 5 runs on the
unmodified `6485811` tree. After the Windows clock was synchronized, it
passed 5 of 5 runs.

## Task A acceptance

Re-run on 2026-12-20 for the revised task text, in a clean worktree of
`0a5956b` with only the Task A changes applied (`make defconfig`, `make`;
`.config` SHA-256 as above).

- `E(1) scripts/qemu-regress.sh --mode boot --repeat 2 --keep-logs`: both
  runs pass, and `build/lkl-logs/boot-1.log` and `boot-2.log` both print
  `init_qtime: boot_time=1798761600 (Unix epoch)`, the default RTC base
  2027-01-01T00:00:00 in Unix time. The base was not changed.
- `make check-emu-headless` passes: `emu-headless-test`, the hunt-hang
  artifact selection, and all four `tests/qemu-regress/shutdown.sh` cases.

## Task E: probe programs

`tests/userland/rt-latency/edf-spin.c` and `edf-spin.h`. The spin loops are
inline assembly, so their instruction counts do not depend on the compiler.
The listings below are `riscv-none-elf-objdump -d` of
`build/tests/userland/rt-latency/edf-spin.o` (addresses and labels
dropped).

`edf_spin_until()` (`--spin`, c_tick), one outer pass:

```
li    a3,1000          # 1
addi  a3,a3,-1         # } EDF_SPIN_INNER = 1000 times
bnez  a3,<addi>        # }
addi  a1,a1,1          # 1
rdtime a2              # 1
bltu  a2,a5,<li>       # 1
```

`EDF_SPIN_OUTER_INSNS` = 1 + 2 * 1000 + 3 = 2004 instructions per pass, and
W = passes * 2004. `edf_spin_iters(n)` is the same inner pair alone, 2
instructions per iteration.

`--harts` (`edf-calib-harts`), one pass:

```
li    t3,64                        # 1
addi  t3,t3,-1 ; bnez t3,<addi>    # 64 times 2
rdtime t4                          # 21 bookkeeping instructions:
sub   t5,t4,a3                     #   gap since the previous read
mv    a3,t4
li    t6,2047
sltu  t0,t5,t6                     #   histogram bin = min(gap, 2047),
neg   t0,t0                        #   computed without a branch
sub   t2,t5,t6
and   t2,t2,t0
add   t2,t2,t6
slli  t2,t2,0x2
add   t2,t2,a4
lw    s0,0(t2)                     #   bin += 1
addi  s0,s0,1
sw    s0,0(t2)
sltu  t0,t1,t5                     #   max = max(max, gap),
neg   t0,t0                        #   without a branch
xor   s0,t5,t1
and   s0,s0,t0
xor   t1,t1,s0
addi  a5,a5,1                      #   pass count
bltu  t4,a2,<li>
```

`HARTS_PASS_INSNS` = 1 + 64 * 2 + 21 = 150 instructions on every pass: the
only branches are the two loop branches, so no pass takes a different path.

Cheapest kernel call (c_sys): slot 0, `ksys_nop()` (`kernel/core/priv.c`),
which enters the kernel, dispatches and returns `ENOERROR`. libc keeps its
stub hidden (`Nop_r`, `lib/libc/riscv/syscalls.c`), so `edf-spin --nop`
issues it with a raw `ecall` on the private slot ABI
(`internal/include/sys/calls.h`), as `tests/userland/user-ptr-negative.c`
does.

Each bracketed loop (`--bracket`, `--nop`, `--settimer`) and each of
`--yield`, `--wake`, `--timer` and `--sleep` runs 32 untimed passes, then
1,000 timed ones, and prints the lower median (element 499 of the 1,000
sorted samples), the minimum and the maximum in `rdtime` steps.
