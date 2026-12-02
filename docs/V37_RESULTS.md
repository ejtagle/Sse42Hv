# V37: rig and Windows evidence (Job 1 merge, then the levers)

Every tag below is a real run; evidence is under `symbols\kd\<tag>\` and the
rig's own `RESULT.json`/`RUN.txt`.  Wall times of pooled runs are CONTENDED and
are not A/B-able; the guest-side markers are.

## 1. Merge tree (`33f1179`), rigs - pool `pool_20261202_134842`, 3 workers

| tag | rig | result |
|---|---|---|
| `v37r1_kat` | OVMF 2-CPU, diag image | **GREEN**: KAT **126/0**, v36 decoder KAT **12/12**, AP-HLT-park 6/6, EFER 6/6, `/init`; prodbased ctrls readback `0x1601E17A` (INVLPG off in this image); host-stack pool 2 slots, `index-check cpu=1 cpuid=1` and `cpu=0 cpuid=0` |
| `v37r1_ovmf` | OVMF 2-CPU, lin image | **GREEN**: `smp: Brought up 1 node, 2 CPUs`, `/init` at 12.9 s guest |
| `v37r1_x2` | OVMF 2-CPU, x2APIC image | **GREEN**: forced x2APIC profile booted to `/init`, 0 VM-entry failures (same 1-CPU behaviour as the v36 x2 rig) |
| `v37r1_clov` | Clover 2-CPU, s3test image | **GREEN**: **2 CPUs** (`smp: Brought up 1 node, 2 CPUs`), `/init` at 15.0 s guest, KAT 126/0, 0 VM-entry failures; driver says `firmware MADT enumerates 2 CPU(s), MP services exposes 1 - 1 CPU(s) provisioned for AP self-start ... the HOST_RSP fast CPU index is DISABLED on this platform` -> the self-start gate is closed **and the fast index is off**, as designed |
| `v37r1_s3c1` | Clover **1-CPU** S3 | **GREEN**: `S3INIT: WAKE-OK`, KAT 126/0, 104,000 exits |

## 2. Windows combination proof - pool `pool_20261202_135416`, 3 workers

Media `55FD134B...84AD` (`winpe_m2_pristine.img`), `diskMode=volatile`,
unchanged before/after every run; image `Sse42HvDxe_v37prod.efi`
sha256 `0748FFE1...53BF5`; host verified quiet at start (0 bochs, 0 build
processes) and no build ran during the pool.

| tag | wall | shell | NUMBER_OF_PROCESSORS=2 | CPU1 triple fault | exit |
|---|---|---|---|---|---|
| `v37w1` | 1811.9 s | **yes**, cmd.exe window at 1466 s (contended; static black screen 879-1466 s) | not captured this arm (keyboard buffer had overflowed during boot) | **none** (0 `GUEST TRIPLE FAULT`) | 0 |
| `v37w3` | 1811.7 s | **yes**, cmd.exe window at 1414 s | not captured this arm (same) | **none** | 0 |
| `v37w2` | 1724.4 s | no - **harness race, not a guest fault**: `Get-FileHash vga_rgb_v37w2.bin ... being used by another process` in `Copy-ParEvidence`, so run_par exited 3 with no RESULT.json; the guest was alive and progressing to 1712 s (com2 45,417 B, frames to 1683 s) | - | **none** | 3 (harness) |

The v36 evidence line fired in all three arms and names the real defect:

```
[Sse42Hv] VM86 dt: SIPI guest LGDT at rip=0x661 addr32=1 ea=0xC
          -> dsbase+ea=0x100C limit=0x3F base=0x1018
          (16-bit decode would read 0x2000: limit=0x0 base=0x0)
```

The firmware+loader exit histogram at ExitBootServices is byte-for-byte the
throughput branch's: `why=ebs total=76934 r0=14694 r10=28841 r12=1 r28=14233
r31=19163 r32=2 sampled0=14694`.

Shell-reach at 1466/1414 s is *contended* (3 guests x 2 vCPUs on 8 logical
CPUs); the same image in a 2-guest pool reaches the shell around 1000 s (v36
`v37w4`-equivalent evidence below fills this in).
