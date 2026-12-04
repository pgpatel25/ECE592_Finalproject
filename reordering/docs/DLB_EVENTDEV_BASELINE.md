# DLB DPDK Eventdev baseline

This guide covers a first performance comparison between DPDK's software
Eventdev (`event_sw`) and the Intel DLB2 Eventdev PMD. It uses DPDK's bundled
`dpdk-test-eventdev` application; a custom benchmark is not required for an
initial throughput and average-forward-latency result.

## What is already installed here

At the time this guide was written:

- `dpdk-test-eventdev` is installed at `/usr/local/bin/dpdk-test-eventdev`.
- `pkg-config --modversion libdpdk` reports `25.07.0`; the DLB2 PMD is also
  installed under `/usr/local/lib64/dpdk/pmds-25.2/`.
- Two Intel DLB2 devices are visible: `0000:78:00.0` (NUMA node 0) and
  `0000:f5:00.0` (NUMA node 1). Both are bound to the `dlb2` kernel driver.
- `/dev/dlb0` and `/dev/dlb1` exist and the current account has device access.
- No reserved 2 MiB hugepages were reported. `--no-huge` below is suitable for
  an initial functional/performance smoke test, but establish a consistent
  hugepage configuration before collecting final performance numbers.

The project also has Intel's DLB 8.14.0 source release in `dlb/`, including the
kernel driver, `libdlb`, and a DPDK patch. `libdlb` is a separate API and is not
required by `dpdk-test-eventdev`.

## Version warning

There are multiple DPDK versions in this environment:

- The DPDK version found through the active `/usr/local` `pkg-config` is
  `25.07.0`.
- The Intel patch in `dlb/dpdk/` targets DPDK `25.11.2`.
- The project also has a `dpdk-22.11.2.tar.xz` archive.

Do not apply the Intel 25.11.2 patch to DPDK 22.11.2, or assume it applies to
the active 25.07.0 installation. The installed test tool can run the
software-only Eventdev test, but it does not provide the Intel release's
kernel-driver-backed DLB vdev. The DPDK 25.11.2 source tree in this project
needs the Intel patch applied and rebuilt before it can access the devices
bound to the `dlb2` kernel driver.

The official DPDK 25.11.2 source archive is
<https://fast.dpdk.org/rel/dpdk-25.11.2.tar.xz>. Extract it into a separate
directory, inspect its top-level directory, and dry-run the patch before
applying it:

```sh
curl -fLO https://fast.dpdk.org/rel/dpdk-25.11.2.tar.xz
tar -tf dpdk-25.11.2.tar.xz | head
tar -xf dpdk-25.11.2.tar.xz
```

From inside the extracted DPDK source directory, dry-run the patch. In this
workspace, the source directory is:

```sh
cd /home/pgpatel/ECE592_Finalproject/reordering/dlb/dpdk/dpdk-stable-25.11.2
patch --dry-run --batch -p1 \
  -i /home/pgpatel/ECE592_Finalproject/reordering/dlb/dpdk/dpdk_dlb_v25.11.2_c52a20c6c3_diff.patch
```

Only proceed if the dry run completes without missing files or failed hunks.
Then apply the patch and rebuild the existing build directory:

```sh
patch --batch -p1 \
  -i /home/pgpatel/ECE592_Finalproject/reordering/dlb/dpdk/dpdk_dlb_v25.11.2_c52a20c6c3_diff.patch
ninja -C build
```

Keep this build isolated from `/usr/local`; do not overwrite the system DPDK
installation for an experiment. Run the resulting
`build/app/dpdk-test-eventdev`, not the `dpdk-test-eventdev` command found on
`PATH`.

## Run the bundled test

`dpdk-test-eventdev` takes EAL options first, then `--`, then test-app options.
The `perf_queue` test reports event throughput; add `--fwd_latency` in a
separate run to measure average event-forward latency. A fixed packet count
makes a run easier to reproduce; `--nb_pkts=0` means run without a packet
limit.

These example commands use lcores 0-4, one producer (lcore 1), two workers
(lcores 2 and 3), and a service core (lcore 4). Throughput runs use one atomic
stage; latency runs use two atomic stages because `--fwd_latency` is disabled
for a one-stage test. Each run processes 10 million events. The software
Eventdev requires a service lcore. Adjust the cores to your allocation, but
keep the choices identical between backends.

### Software-only reference

`--no-pci` prevents PCI devices from being used; `event_sw0` explicitly creates
the software Eventdev.

```sh
cd /home/pgpatel/ECE592_Finalproject/reordering
mkdir -p results/eventdev

dpdk-test-eventdev -l 0-4 -S 4 --no-huge --no-pci --vdev=event_sw0 -- \
  --test=perf_queue --dev=0 --plcores=1 --wlcores=2,3 \
  --stlist=a --nb_pkts=10000000 \
  | tee results/eventdev/software-throughput.txt

dpdk-test-eventdev -l 0-4 -S 4 --no-huge --no-pci --vdev=event_sw0 -- \
  --test=perf_queue --dev=0 --plcores=1 --wlcores=2,3 \
  --stlist=a,a --nb_pkts=10000000 --fwd_latency \
  | tee results/eventdev/software-latency.txt
```

### DLB2 hardware

This uses the Intel-patched `dlb2_event` virtual device to access `/dev/dlb0`,
which is backed by the DLB on NUMA node 0. The vdev needs the patched build
described above. `--no-pci` avoids probing PCI devices; do not bind this DLB to
`vfio-pci` for this kernel-driver-backed mode.

```sh
cd /home/pgpatel/ECE592_Finalproject/reordering
mkdir -p results/eventdev
cd dlb/dpdk/dpdk-stable-25.11.2

./build/app/dpdk-test-eventdev -l 0-4 -S 4 --no-huge --no-pci \
  --vdev=dlb2_event -- \
  --test=perf_queue --dev=0 --plcores=1 --wlcores=2,3 \
  --stlist=a --nb_pkts=10000000 \
  | tee /home/pgpatel/ECE592_Finalproject/reordering/results/eventdev/dlb2-throughput.txt

./build/app/dpdk-test-eventdev -l 0-4 -S 4 --no-huge --no-pci \
  --vdev=dlb2_event -- \
  --test=perf_queue --dev=0 --plcores=1 --wlcores=2,3 \
  --stlist=a,a --nb_pkts=10000000 --fwd_latency \
  | tee /home/pgpatel/ECE592_Finalproject/reordering/results/eventdev/dlb2-latency.txt
```

The `--stlist=a` setting tests atomic scheduling. Repeat with `--stlist=p` for
parallel scheduling or `--stlist=o` for ordered scheduling, using the same
setting in the software and DLB2 runs. `perf_atq` is another option when you
want to measure the all-types-queue configuration.

Run only when the DLB device is available for your experiment: these tests
configure a scheduling domain and consume DLB resources while running. The
example uses `--no-huge` because there are currently no reserved hugepages.
For final numbers, coordinate a hugepage allocation with the machine
administrator and use the same memory mode and NUMA placement for both runs.
Avoid changing system hugepage settings on a shared host without approval.

## Interpreting and recording results

The built-in latency option measures average forward latency; it does not
provide a full latency distribution such as p50/p99. A custom benchmark is
needed for percentiles or application-specific processing.

For the software run, `driver: event_sw` confirms that the software event
device was selected. `nb_pkts: 10000000` is the requested number of synthetic
events; no Ethernet packets are being sent. The test uses one producer and two
workers, with `sched_type_list: {A}` indicating one atomic-scheduling stage.
Atomic scheduling prevents two workers from processing the same flow at the
same time.

`10.000 mpps avg` means approximately 10 million events per second for this
run. The worker packet counts are printed in hexadecimal: `4c4b37` and
`4c4b49` are 4,999,991 and 5,000,009, respectively. Together they account for
the 10 million events, split almost exactly 50/50. `Result: Success` means the
test completed and passed its checks; it does not mean the DLB hardware was
used. Check the `driver` line to identify the backend.

For a fair comparison, keep the DPDK build, test, lcore assignment, NUMA node,
scheduling type, producer/worker counts, packet count, and memory setup the
same. Record at least:

- DPDK version/build and DLB driver/PMD mode
- DLB PCI address and NUMA node, or `event_sw0`
- Test name, scheduling type, producer/worker lcores, and event count
- Throughput (events/s) and average forward latency (cycles or time)
- CPU frequency/load and memory/hugepage configuration
- Power measurement method, measurement duration, and idle/reference power

Throughput and latency should be measured in separate runs because enabling
latency instrumentation can affect throughput. Power is measured outside this
application; use the same measurement window and system conditions for each
backend.

## Useful checks

```sh
command -v dpdk-test-eventdev
pkg-config --modversion libdpdk
dpdk-devbind.py -s | grep -A3 -B2 -i 'Dynamic Load Balancer'
ls -l /dev/dlb0 /dev/dlb1
grep -E 'HugePages_Total|Hugepagesize' /proc/meminfo
```

DPDK's official `dpdk-test-eventdev` documentation:
<https://doc.dpdk.org/guides/tools/testeventdev.html>
