# ktop

**CPU, memory, processes and GPUs on one screen, from a single binary of about 60 KB.**

[![CI](https://github.com/MrBubsters/ktop/actions/workflows/ci.yml/badge.svg)](https://github.com/MrBubsters/ktop/actions/workflows/ci.yml)
[![Latest release](https://img.shields.io/github/v/release/MrBubsters/ktop)](https://github.com/MrBubsters/ktop/releases/latest)

ktop is an htop-style dashboard for Linux servers and workstations. It shows the CPU, memory and process meters you know from htop, and adds a GPU panel that appears when the machine has a GPU. If you keep `htop` in one pane and `watch nvidia-smi` in another, ktop puts both on one screen.

```text
 ktop  gpu-box-01 · Ubuntu 24.04.1 LTS · 6.8.0-45-generic        up 12 days, 04:17:53  14:02:31

 CPU Intel Core i7-9700K - 8 threads ──────────────────────────────────────────────────────────
 0[|||||||||||           41.2%]  3[||||||                22.1%]  6[|||                   12.9%]
 1[||                     8.7%]  4[|                      3.4%]  7[||||||||              30.5%]
 2[||||||||||||||||||||||95.3%]  5[||||||||||||||||||    67.8%]
 Avg[||||||||||             35.2%]  Load 2.84 2.31 1.97   Tasks 212, 3 running   Temp 54°C

 Memory 31.3G total ───────────────────────────────────────────────────────────────────────────
 Mem[|||||||||||||||||9.82G/31.3G]  used 9.82G   buffers 412M   cache 14.6G   avail 20.9G
 Swp[                    0B/8.00G]  swap 0.0% in use

 GPU0 NVIDIA GeForce RTX 4070 SUPER ───────────────────────────────────────────────────────────
 Util[||||||||||||||||||||||||||||||||||||  87%]  Temp 61°C   Fan 45%   Clock 2505 MHz
 VRAM[||||||||||||||||||||||||||||||9.41G/12.0G]  Power 182W / 220W   Procs 2

 GPU      PID USER           VRAM  COMMAND
   0    41873 maya          8.92G  python3
   0     2210 root           486M  Xorg

     PID USER      S  CPU%* MEM%    RES     TIME+  COMMAND
   41873 maya      R 296.4  18.7  5.86G   3h12:44  python3 train.py --config configs/vit-b16.yam
   41902 maya      S  41.2   2.1   672M  27:09.51  python3 -c from multiprocessing.spawn import
    2210 root      S   3.1   0.4   131M  14:52.07  /usr/lib/xorg/Xorg -core :0 -seat seat0 -auth
   52117 maya      R   0.7   0.0  2.25M   0:00.42  ktop
    1184 root      S   0.3   0.1  38.4M   5:31.90  /usr/bin/containerd
       1 root      S   0.0   0.0  12.9M   0:09.83  /sbin/init
       2 root      S   0.0   0.0     0B   0:00.11  [kthreadd]
```

*An example of the `ktop --once` layout with made-up figures, shown without color. The live view is colored and adds history graphs, a scrolling process list and a key bar. To see it moving, run `ktop --demo`: it simulates a two-GPU server, so you can try every key on any machine.*

## Why ktop

- **GPUs are built in.** Utilization, VRAM, temperature, fan, clock and power for NVIDIA and AMD cards, plus the processes using each NVIDIA GPU. There is nothing to configure, and the panel is absent on machines without a GPU.
- **It is small.** One C file compiles to a binary of about 60 KB. It needs no ncurses, starts no child processes and runs on a single thread of its own.
- **It is light on the machine it watches.** Without the GPU panel it used about half the CPU and less than half the memory of htop in the test below.
- **It is easy to put on a server.** Build it with only a C compiler and `make`, or copy the static binary to any Linux machine of the same architecture.
- **It works in scripts.** `ktop --once` prints one snapshot as plain text and exits, with no terminal needed.
- **It degrades cleanly.** It falls back to ASCII on non-UTF-8 locales, honours `NO_COLOR`, and shows history graphs for CPU, each GPU and memory when there is room.

## ktop and htop

htop is a full process manager. ktop is a monitor: it shows more hardware on one screen and uses less to do it, but it does not manage processes.

| | ktop | htop |
| --- | --- | --- |
| Per-core CPU, memory, swap, load, process list | Yes | Yes |
| GPU VRAM, temperature, power, fan and per-process VRAM | Yes, on the same screen | Needs a second tool such as `nvidia-smi` or `nvtop` |
| Plain-text snapshot for scripts (`--once`) | Yes | No |
| Runtime dependencies | libc only | libc and ncurses |
| Resident memory in the test below, no GPU panel | 2.3 MB | 5.5 MB |
| CPU use in the test below, no GPU panel | 0.6% | 1.3% |
| Kill, renice, search, filter, tree view, custom columns | No | Yes |

Use htop when you need to act on processes. Use ktop when you want to see what the whole machine is doing, GPUs included.

## Install

ktop runs on Linux. Prebuilt binaries are published for `x86_64` and `aarch64`.

### Prebuilt binary

```bash
curl -fsSL -o ktop "https://github.com/MrBubsters/ktop/releases/latest/download/ktop-linux-$(uname -m)"
chmod +x ktop
sudo mv ktop /usr/local/bin/
```

This build needs glibc 2.35 or newer, which means Ubuntu 22.04, Debian 12, Fedora 36 or later. On older or musl-based systems such as Alpine, take the static build instead. It runs on any Linux of the same architecture but has no NVIDIA panel:

```bash
curl -fsSL -o ktop "https://github.com/MrBubsters/ktop/releases/latest/download/ktop-static-linux-$(uname -m)"
```

Each release also carries a `SHA256SUMS` file for checking the downloads.

### From source

You need a C compiler, `make` and the libc headers. NVIDIA headers and ncurses are not required.

```bash
git clone https://github.com/MrBubsters/ktop.git
cd ktop
make
sudo make install        # installs /usr/local/bin/ktop and its man page
```

| Command | Result |
| --- | --- |
| `make` | `./ktop`, about 60 KB |
| `make static` | `./ktop-static`: self-contained, smallest memory use, no NVIDIA support |
| `make test` | Unit tests under AddressSanitizer and UBSan |
| `sudo make install` | Installs to `/usr/local`; set `PREFIX` to change it |
| `sudo make uninstall` | Removes the installed files |

## Usage

```bash
ktop                      # the full dashboard
ktop -d 2                 # refresh every 2 seconds
ktop --no-procs           # meters only: the lightest way to watch a busy machine
ktop --demo               # a simulated two-GPU server: try ktop without a GPU
ktop --once               # print one snapshot and exit
ssh myserver ktop --once  # a quick look at a remote machine
```

Press `h` inside ktop for the key list and the color legend.

### Keys

| Key | Action |
| --- | --- |
| `h` `F1` `?` | Help and color legend |
| `b` `F2` | Bar style: htop `||||` or solid blocks |
| `g` `F3` | Show or hide the history graphs |
| `t` `F4` | Show or hide the process list (hidden means `/proc` is not scanned) |
| `P` / `M` | Sort processes by CPU / memory |
| arrows, `j` `k`, `PgUp` `PgDn`, `Home` `End` | Scroll the process list |
| `+` / `-` | Change the refresh delay |
| `space` | Pause or resume |
| `q` `F10` `Esc` | Quit |

### Options

```
-d, --delay SEC   refresh interval in seconds (default 1.0, minimum 0.2)
    --blocks      solid block bars instead of htop-style |||| bars
    --no-graphs   hide the history graphs
    --no-procs    no process list (and no /proc scan: lowest CPU use)
    --no-gpu      skip GPU detection (lowest memory use)
-m, --sort-mem    sort processes by memory instead of CPU
    --no-color    disable colors (NO_COLOR is honoured too)
    --ascii       plain ASCII glyphs (automatic on non-UTF-8 locales)
    --once        print one snapshot to stdout and exit
    --demo        show a simulated GPU server instead of this machine
-V, --version     show the version
-h, --help        show this help
```

## GPU support

| Vendor | Source | Readings |
| --- | --- | --- |
| NVIDIA | The driver's own `libnvidia-ml`, loaded at run time only when the driver is present | Utilization, VRAM, temperature, fan, clock, power and power limit, per-process VRAM |
| AMD | `amdgpu` sysfs | Utilization, VRAM, temperature, fan, clock, power and power cap |

Nothing extra has to be installed: `libnvidia-ml` ships with the NVIDIA driver. A reading that a card or driver does not expose is left out. Other GPUs, including Intel, are not shown.

## Resource use

Measured on a Ryzen 7 2700X (16 threads, about 490 tasks) with an RTX 2070 SUPER, 140x50 terminal, 1 s refresh, with a benchmark loading the machine. Figures are medians of three 20 s runs. CPU is the share of one core.

| Run | CPU | Resident memory | Private memory |
| --- | --- | --- | --- |
| `htop` 3.4.1 (no GPU readings) | 1.3% | 5.5 MB | 2.3 MB |
| `ktop` (NVIDIA GPU) | 1.2% | 22.8 MB | 16.5 MB |
| `ktop --no-gpu` | 0.6% | 2.3 MB | 0.34 MB |
| `ktop --no-gpu --no-procs` | under 0.1% | 2.2 MB | 0.26 MB |
| `ktop-static` (no NVIDIA support) | 0.6% | 1.2 MB | 1.2 MB |

Without the NVIDIA panel, ktop uses less than half the resident memory of htop. With it, ktop uses about four times as much, and that memory belongs to NVIDIA's library: most of it is allocated when NVML initialises, and NVML also loads `libcuda` (about 4 MB of the resident figure) and starts a driver thread. A machine without the NVIDIA driver never loads it.

htop sent less terminal output in this test: about 1.5 KB/s against 2.6 to 3.4 KB/s for ktop with the process list shown.

## Troubleshooting

| Symptom | What to do |
| --- | --- |
| No GPU panel | ktop found no NVIDIA driver and no AMD card. Check that `nvidia-smi` works, or that the card uses the `amdgpu` driver. |
| `NVML: Driver/library version mismatch` | The NVIDIA driver was updated but the old kernel module is still loaded. Reboot or reload the module. |
| `NVIDIA GPU present: this static build has no NVIDIA support` | Use the regular `ktop` build instead of `ktop-static`. |
| Boxes or question marks where bars should be | Your terminal or locale is not UTF-8. Run `ktop --ascii`. |
| `ktop: not a terminal` | Output is piped or redirected. Use `ktop --once`. |
| `Terminal too small` | ktop needs at least 40 columns and 12 rows. |
| A `GLIBC_...` version error on start | Your system's glibc is older than the prebuilt binary expects. Use the static build or build from source. |

## Limitations

- ktop is view only. It cannot kill, renice, search, filter or show a process tree.
- It runs on Linux only, because it reads `/proc` and `/sys` directly.
- GPUs are read on the same thread as the screen, so a hung GPU driver would stall the display. `--no-gpu` avoids the driver altogether.
- Non-ASCII characters in process, user and host names are shown as `?`.
- Per-process GPU memory is listed for NVIDIA only.

## Development

The whole program is [ktop.c](ktop.c), and the tests are in [tests/test_ktop.c](tests/test_ktop.c). Run `make test` before sending a change; CI runs the same tests on every push. `ktop --demo` runs the interface on simulated data, which is the easiest way to work on the display without a GPU. Pushing a tag such as `v2.1.0` that matches the version in `ktop.c` builds the binaries and publishes a release.

The name is a nod to htop, the inspiration for the interface.
