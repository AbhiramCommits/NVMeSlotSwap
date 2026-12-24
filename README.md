# NVMeSlotSwap

A user-space NVMe driver in C and C++17 that updates a controller's firmware in its A/B slots while
I/O runs, and measures what the host notices: lost commands, wrong data, and the longest pause.
It runs against an emulated controller in this repository, or through VFIO against a PCI one.

Environment: Apple M3, macOS 27.2; QEMU 10.0.13 with a Debian guest (Linux 6.12) in Docker.

## Results

### QEMU's NVMe controller

This controller was written independently of the driver. A Linux guest gives it to the driver
through `vfio-pci` and an emulated IOMMU: 8 KiB commands, 70% reads, 32 outstanding per queue, about
2 seconds, median of 3 runs ([`results/qemu.json`](results/qemu.json)).

| Run | Completed | Lost | Failed | Wrong data | Longest pause | Reset |
|---|---:|---:|---:|---:|---:|---:|
| 1 queue | 129,172 | 0 | 0 | 0 | 0.9 ms | - |
| 4 queues | 145,233 | 0 | 0 | 0 | 1.6 ms | - |
| 4 queues, controller reset during the run | 145,965 | 0 | 0 | 0 | 3.3 ms | 1.9 ms |
| Firmware slot activation | blocked: no device support | | | | | |

QEMU answers the Firmware Slot log page but refuses Firmware Image Download as an unknown command.
After the last run, a script outside the guest read the disk image: all 16,384 blocks were valid and
held exactly the 43,755 writes that the driver had counted.

### Driver self-consistency tests

Here the controller is [`src/device_sim.c`](src/device_sim.c), written together with the driver.
4 queues, 32 outstanding, median of 3 runs ([`results/report.md`](results/report.md)).

| Scenario | Completed | Lost | Failed | Wrong data | Pause at activation | Reset |
|---|---:|---:|---:|---:|---:|---:|
| No firmware activity | 1,990,267 | 0 | 0 | 0 | - | - |
| Commit action 3: activate immediately | 1,819,321 | 0 | 0 | 0 | 1.5 ms | - |
| Commit action 2: activate at a reset | 1,296,624 | 0 | 0 | 0 | 2.7 ms | 2.4 ms |
| Action 3, new firmware fails its self test | 1,981,597 | 0 | 0 | 0 | 1.5 ms | - |

In the last scenario the controller went back to the old slot in every run. The emulated controller
stops fetching commands for a configured 1.5 ms during activation, so the pauses for action 3
mostly measure that setting.

### What this says about "no interruption to host I/O"

The self-consistency tests show that the driver keeps every command and all data across an
activation, if the controller behaves as I modelled it. The QEMU runs show that the queues,
doorbells, DMA and resets work on a controller I did not write, but not that any firmware can be
activated without interrupting I/O.

## Validated and not validated

| | Emulated here | QEMU | Real SSD |
|---|---|---|---|
| Enable, reset, Identify, slot log page | yes | yes | no |
| Queues, doorbells, phase tags, two-page transfers | yes | yes | no |
| Firmware download, commit, activation, rollback | yes | no device support | no |
| Pause and latency of a real activation | no | no | no |

The last two rows need an SSD that has a spare writable slot and supports activation without a reset.

The checks themselves are tested: a planted lost write and a planted lost completion are both
reported.

## How it works

```
workload.cpp   one thread and queue pair each; every write stores a new version of its blocks
driver.cpp     enable, Identify, queue creation, firmware download and commit
queue.c        submission and completion rings, doorbells
     |                                   |
device_sim.c, fw_slots.c            backend_vfio.cpp
emulated controller, 7 slots        PCI controller: BAR0 and DMA through the IOMMU
```

A firmware image is sent in 4 KiB pieces, then committed. The emulated controller checks its SHA-256
before it writes a slot, and slot 1 is read-only. The image format is this project's own.
[`docs/design.md`](docs/design.md) lists the rules for rings, ordering and slots.

## How to run

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure        # 25 tests
./build/nvmeslotswap swap-test --queues 4 --action 3
python3 tools/run_experiments.py                  # writes results/report.md

docker build -t nvme-qemu qemu                    # QEMU, a guest kernel, a compiler
docker run --rm -v "$PWD":/w -w /w nvme-qemu qemu/run.sh
```

Add `--device /dev/kvm` to the last command on a Linux host with KVM. `nvmeslotswap help` lists the
other commands. For a controller on your own PCI bus, see [`docs/qemu.md`](docs/qemu.md): the tests
overwrite its data.

## What I learned

- My driver and my emulated controller agreed with each other and were both wrong. All 23 tests
  passed, but QEMU's controller refused the first queue: I had swapped the queue ID and the queue
  size in the create command, on both sides.
- The next failure was the doorbell. I wrote a counter that never wraps, but NVMe expects a ring
  index, so everything stopped after the first seven commands of an eight-entry queue.
- My integrity check could not fail in the way that mattered. Each block always got the same
  content, so a lost write looked fine. Now every write has a version.
- "0 dropped" was also weak: a lost completion made the test hang instead of being counted.

## Limitations

- No real SSD has been used, and the driver has never activated firmware outside my own emulation.
- QEMU ran without hardware virtualization for the table above, so its times say little about speed.
  CI repeats the same run on x86-64 with KVM.
- The workload finishes its outstanding commands before a controller reset. Commands that a reset
  cuts off are not retried.
- Completions are polled; there are no interrupts. One namespace with 4 KiB blocks, and at most two
  pages per command.
