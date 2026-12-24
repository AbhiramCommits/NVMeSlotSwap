# NVMeSlotSwap experiment results

Generated: 2026-12-24T13:56:25Z  

Host: macOS-27.2.1-arm64-arm-64bit-Mach-O  

Repetitions per scenario: 3 (median reported)


These are driver self-consistency tests: the controller is `src/device_sim.c`, written together with the driver. They show that the two agree and that the checks pass, not that an SSD would behave this way. Service times are modelled.


## Scenario comparison

| Scenario | Queues | IOPS | Completed | Dropped | Failed | Integrity errors | p50 | p99 | p99.9 | Max completion gap | Controller downtime |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline (no firmware activity) | 4 | 988,540 | 1,990,267 | 0 | 0 | 0 | 118.8 µs | 278.5 µs | 1.05 ms | 2.33 ms | 0.0 µs |
| CA=3 activate immediately (no reset) | 4 | 905,988 | 1,819,321 | 0 | 0 | 0 | 118.8 µs | 622.6 µs | 2.10 ms | 3.49 ms | 0.0 µs |
| CA=2 activate on next reset | 4 | 645,046 | 1,296,624 | 0 | 0 | 0 | 118.8 µs | 2.88 ms | 4.19 ms | 4.27 ms | 2.39 ms |
| CA=3 with failed post-activation self test | 4 | 980,920 | 1,981,597 | 0 | 0 | 0 | 118.8 µs | 294.9 µs | 1.05 ms | 2.82 ms | 0.0 µs |

## Swap window versus steady state

The swap window is ±200 ms around the activation timestamp. The activation gap is the longest interval with no completions whose two ends fall in the 20 ms after the activation timestamp, which isolates the controller's own interruption from scheduler noise elsewhere in the run. Percentiles are median-of-3 across repetitions.

| Scenario | Steady p50 | Steady p99 | Steady p99.9 | Window p50 | Window p99 | Window p99.9 | Activation gap | Window samples |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| CA=3 activate immediately (no reset) | 118.8 µs | 622.6 µs | 2.10 ms | 118.8 µs | 786.4 µs | 2.10 ms | 1.54 ms | 181,553 |
| CA=2 activate on next reset | 118.8 µs | 2.88 ms | 4.19 ms | 118.8 µs | 950.3 µs | 3.01 ms | 2.74 ms | 157,563 |
| CA=3 with failed post-activation self test | 118.8 µs | 294.9 µs | 1.05 ms | 118.8 µs | 327.7 µs | 1.57 ms | 1.52 ms | 193,231 |

## Queue scaling (CA=3)

| Queue pairs | IOPS | p99 | p99.9 | Max gap | Dropped | Integrity errors |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 271,655 | 122.9 µs | 139.3 µs | 2.25 ms | 0 | 0 |
| 2 | 539,651 | 131.1 µs | 196.6 µs | 1.58 ms | 0 | 0 |
| 4 | 917,023 | 557.1 µs | 2.23 ms | 3.26 ms | 0 | 0 |
| 8 | 274,279 | 4.98 ms | 9.44 ms | 5.62 ms | 0 | 0 |

## Rollback verification

- `failed_commit` runs: rollback observed in all repetitions; active slot before=[1] after=[1].
- Dropped commands: 0; integrity errors: 0; failed completions: 0.
- Successful CA=3 activation: active slot before=[1] after=[2], verified via log page 0x03 in all runs.

## The same driver on QEMU's NVMe controller

QEMU emulator version 10.0.13 (Debian 1:10.0.13+ds-0+deb13u1), accelerator tcg, through vfio-pci; median of 3 runs, worst case for the error columns. Written by `qemu/run.sh`.

| Run | IOPS | Completed | Lost | Failed | Wrong reads | Wrong at the end | p50 | p99 | Longest gap | Reset |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| I/O, 1 queue | 64,414 | 129,172 | 0 | 0 | 0 | 0 | 237.6 µs | 524.3 µs | 875.8 µs | - |
| I/O, 4 queues | 72,010 | 145,233 | 0 | 0 | 0 | 0 | 819.2 µs | 2.23 ms | 1.65 ms | - |
| I/O, 4 queues, controller reset | 72,127 | 145,965 | 0 | 0 | 0 | 0 | 819.2 µs | 2.23 ms | 3.32 ms | 1.93 ms |

- Firmware Image Download: refused (invalid opcode), so slot activation was not tested here.
- Disk image, read outside the guest after the last run: 0 bad of 16,384 blocks; 43,755 writes in the image, 43,755 counted by the driver.
